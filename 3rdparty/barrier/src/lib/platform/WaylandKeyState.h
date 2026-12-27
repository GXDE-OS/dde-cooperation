// SPDX-FileCopyrightText: 2026 GXDE OS
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "barrier/KeyState.h"
#include "barrier/KeyMap.h"

#include <cstdint>
#include <string>

struct xkb_context;
struct xkb_keymap;
struct xkb_state;
class IEventQueue;
class WaylandScreen;

//! Key state for the Wayland/flakewm backend.
/*!
Uses xkbcommon for key symbol mapping. On the server side the keymap comes
from the input-capture EIS keyboard device; on the client side it is the
default keymap that is also uploaded to the virtual keyboard.
*/
class WaylandKeyState : public KeyState {
public:
    WaylandKeyState(WaylandScreen* screen, IEventQueue* events);
    ~WaylandKeyState() override;

    void init(int fd, std::size_t len);
    void initDefaultKeymap();
    std::string keymapString() const;

    // IKeyState overrides
    bool fakeCtrlAltDel() override;
    KeyModifierMask pollActiveModifiers() const override;
    SInt32 pollActiveGroup() const override;
    void pollPressedKeys(KeyButtonSet& pressedKeys) const override;

    KeyID mapKeyFromKeyval(std::uint32_t keyval) const;
    void updateXkbState(std::uint32_t keyval, bool pressed);
    void updateXkbStateFromModifiers(std::uint32_t depressed, std::uint32_t latched,
                                     std::uint32_t locked, std::uint32_t group);

protected:
    void getKeyMap(barrier::KeyMap& keyMap) override;
    void fakeKey(const Keystroke& keystroke) override;

private:
    std::uint32_t convertModMask(std::uint32_t xkbMask) const;
    void assignGeneratedModifiers(std::uint32_t keycode, barrier::KeyMap::KeyItem& item);

    WaylandScreen* m_screen = nullptr;
    xkb_context* m_xkbContext = nullptr;
    xkb_keymap* m_keymap = nullptr;
    xkb_state* m_state = nullptr;
};
