// SPDX-FileCopyrightText: 2026 GXDE OS
// SPDX-License-Identifier: GPL-3.0-or-later

#include "platform/WaylandKeyState.h"
#include "platform/WaylandScreen.h"
#include "platform/XWindowsUtil.h"

#include "base/Log.h"

#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

WaylandKeyState::WaylandKeyState(WaylandScreen* screen, IEventQueue* events)
    : KeyState(events), m_screen(screen)
{
    m_xkbContext = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    initDefaultKeymap();
}

WaylandKeyState::~WaylandKeyState()
{
    if (m_state)
        xkb_state_unref(m_state);
    if (m_keymap)
        xkb_keymap_unref(m_keymap);
    if (m_xkbContext)
        xkb_context_unref(m_xkbContext);
}

void WaylandKeyState::initDefaultKeymap()
{
    if (m_keymap)
        xkb_keymap_unref(m_keymap);
    m_keymap = xkb_keymap_new_from_names(m_xkbContext, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (m_state)
        xkb_state_unref(m_state);
    m_state = xkb_state_new(m_keymap);
}

void WaylandKeyState::init(int fd, std::size_t len)
{
    if (fd < 0 || len == 0)
        return;

    std::string buffer(len + 1, '\0');
    lseek(fd, 0, SEEK_SET);
    const ssize_t size = read(fd, &buffer[0], len);
    if (size < static_cast<ssize_t>(len)) {
        LOG((CLOG_NOTE "Failed to read XKB keymap: %s", strerror(errno)));
        return;
    }

    // xkb_keymap_new_from_buffer() fails when the buffer carries a trailing
    // NUL byte. libei keymaps are mmap'd files whose size is the exact keymap
    // length, so use the string constructor with a terminated copy.
    xkb_keymap* keymap = xkb_keymap_new_from_string(m_xkbContext, buffer.c_str(),
                                                    XKB_KEYMAP_FORMAT_TEXT_V1,
                                                    XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!keymap) {
        LOG((CLOG_NOTE "Failed to compile XKB keymap, using default"));
        initDefaultKeymap();
        return;
    }

    if (m_keymap)
        xkb_keymap_unref(m_keymap);
    m_keymap = keymap;
    if (m_state)
        xkb_state_unref(m_state);
    m_state = xkb_state_new(m_keymap);
}

std::string WaylandKeyState::keymapString() const
{
    if (!m_keymap)
        return {};
    char* str = xkb_keymap_get_as_string(m_keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
    if (!str)
        return {};
    std::string result(str);
    free(str);
    return result;
}

bool WaylandKeyState::fakeCtrlAltDel()
{
    return false;
}

KeyModifierMask WaylandKeyState::pollActiveModifiers() const
{
    if (!m_state)
        return 0;
    const std::uint32_t xkbMask = xkb_state_serialize_mods(m_state, XKB_STATE_MODS_EFFECTIVE);
    return convertModMask(xkbMask);
}

SInt32 WaylandKeyState::pollActiveGroup() const
{
    if (!m_state)
        return 0;
    return xkb_state_serialize_layout(m_state, XKB_STATE_LAYOUT_EFFECTIVE);
}

void WaylandKeyState::pollPressedKeys(KeyButtonSet&) const
{
    // The EIS stream reports presses as they happen; no polling API exists.
}

std::uint32_t WaylandKeyState::convertModMask(std::uint32_t xkbMask) const
{
    if (!m_keymap)
        return 0;

    std::uint32_t barrierMask = 0;
    for (xkb_mod_index_t i = 0; i < xkb_keymap_num_mods(m_keymap); ++i) {
        if ((xkbMask & (1u << i)) == 0)
            continue;
        const char* name = xkb_keymap_mod_get_name(m_keymap, i);
        if (!name)
            continue;
        if (strcmp(name, XKB_MOD_NAME_SHIFT) == 0)
            barrierMask |= (1u << kKeyModifierBitShift);
        else if (strcmp(name, XKB_MOD_NAME_CAPS) == 0)
            barrierMask |= (1u << kKeyModifierBitCapsLock);
        else if (strcmp(name, XKB_MOD_NAME_CTRL) == 0)
            barrierMask |= (1u << kKeyModifierBitControl);
        else if (strcmp(name, XKB_MOD_NAME_ALT) == 0)
            barrierMask |= (1u << kKeyModifierBitAlt);
        else if (strcmp(name, XKB_MOD_NAME_LOGO) == 0)
            barrierMask |= (1u << kKeyModifierBitSuper);
    }
    return barrierMask;
}

void WaylandKeyState::assignGeneratedModifiers(std::uint32_t keycode,
                                               barrier::KeyMap::KeyItem& item)
{
    item.m_generates = 0;
    item.m_lock = false;
    if (!m_keymap)
        return;

    std::uint32_t modsGenerates = 0;
    xkb_state* state = xkb_state_new(m_keymap);
    if (!state)
        return;

    const enum xkb_state_component changed = xkb_state_update_key(state, keycode, XKB_KEY_DOWN);
    if (changed) {
        for (xkb_mod_index_t m = 0; m < xkb_keymap_num_mods(m_keymap); ++m) {
            if (xkb_state_mod_index_is_active(state, m, XKB_STATE_MODS_LOCKED))
                item.m_lock = true;
            if (xkb_state_mod_index_is_active(state, m, XKB_STATE_MODS_EFFECTIVE))
                modsGenerates |= (1u << m);
        }
    }
    xkb_state_update_key(state, keycode, XKB_KEY_UP);
    xkb_state_unref(state);

    item.m_generates = convertModMask(modsGenerates);
}

void WaylandKeyState::getKeyMap(barrier::KeyMap& keyMap)
{
    if (!m_keymap)
        return;

    const xkb_keycode_t minKeycode = xkb_keymap_min_keycode(m_keymap);
    const xkb_keycode_t maxKeycode = xkb_keymap_max_keycode(m_keymap);

    for (xkb_keycode_t keycode = minKeycode; keycode <= maxKeycode; ++keycode) {
        if (xkb_keymap_num_layouts_for_key(m_keymap, keycode) == 0)
            continue;

        for (xkb_layout_index_t group = 0; group < xkb_keymap_num_layouts(m_keymap); ++group) {
            for (xkb_level_index_t level = 0;
                 level < xkb_keymap_num_levels_for_key(m_keymap, keycode, group); ++level) {
                const xkb_keysym_t* syms = nullptr;
                xkb_mod_mask_t masks[64];
                const int numSyms = xkb_keymap_key_get_syms_by_level(m_keymap, keycode, group,
                                                                     level, &syms);
                const int numMasks = xkb_keymap_key_get_mods_for_level(m_keymap, keycode, group,
                                                                       level, masks, 64);
                if (numSyms == 0)
                    continue;
                if (numSyms > 1) {
                    LOG((CLOG_WARN "Multiple keysyms per keycode are not supported (keycode %d)",
                         keycode));
                }

                barrier::KeyMap::KeyItem item{};
                const KeyID keyid =
                        static_cast<KeyID>(XWindowsUtil::mapKeySymToKeyID(static_cast<KeySym>(syms[0])));
                if (keyid == kKeyNone)
                    continue;

                item.m_id = keyid;
                item.m_button = static_cast<KeyButton>(keycode) - 8;
                item.m_group = group;

                std::uint32_t sensitiveMask = 0;
                for (int n = 0; n < numMasks; ++n)
                    sensitiveMask |= masks[n];
                item.m_sensitive = convertModMask(sensitiveMask);

                std::uint32_t requiredMask = 0;
                for (int n = 0; n < numMasks; ++n)
                    requiredMask |= masks[n];
                item.m_required = convertModMask(requiredMask);

                assignGeneratedModifiers(keycode, item);

                if ((item.m_sensitive & KeyModifierShift) != 0
                    && (item.m_sensitive & KeyModifierCapsLock) != 0) {
                    item.m_required &= ~KeyModifierShift;
                    item.m_required |= KeyModifierCapsLock;
                    keyMap.addKeyEntry(item);
                    item.m_required |= KeyModifierShift;
                    item.m_required &= ~KeyModifierCapsLock;
                }

                keyMap.addKeyEntry(item);
            }
        }
    }

    keyMap.allowGroupSwitchDuringCompose();
}

void WaylandKeyState::fakeKey(const Keystroke& keystroke)
{
    if (keystroke.m_type != Keystroke::kButton)
        return;

    if (m_screen) {
        m_screen->fakeKey(keystroke.m_data.m_button.m_button,
                          keystroke.m_data.m_button.m_press);
    }
}

KeyID WaylandKeyState::mapKeyFromKeyval(std::uint32_t keyval) const
{
    if (!m_state)
        return kKeyNone;
    const xkb_keysym_t keysym = xkb_state_key_get_one_sym(m_state, keyval);
    return static_cast<KeyID>(XWindowsUtil::mapKeySymToKeyID(static_cast<KeySym>(keysym)));
}

void WaylandKeyState::updateXkbState(std::uint32_t keyval, bool pressed)
{
    if (!m_state)
        return;
    xkb_state_update_key(m_state, keyval, pressed ? XKB_KEY_DOWN : XKB_KEY_UP);
}

void WaylandKeyState::updateXkbStateFromModifiers(std::uint32_t depressed,
                                                  std::uint32_t latched,
                                                  std::uint32_t locked,
                                                  std::uint32_t group)
{
    if (!m_state)
        return;
    xkb_state_update_mask(m_state, depressed, latched, locked, 0, 0, group);
}
