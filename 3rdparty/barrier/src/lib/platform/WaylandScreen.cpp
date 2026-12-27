// SPDX-FileCopyrightText: 2026 GXDE OS
// SPDX-License-Identifier: GPL-3.0-or-later

#include "platform/WaylandScreen.h"
#include "platform/WaylandClipboardImage.h"
#include "platform/WaylandEventQueueBuffer.h"
#include "platform/WaylandKeyState.h"

#include "barrier/protocol_types.h"
#include "base/Event.h"
#include "base/IEventQueue.h"
#include "base/Log.h"
#include "base/TMethodEventJob.h"

#include <libei.h>
#include <linux/input-event-codes.h>
#include <wayland-client.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <thread>
#include <unistd.h>

namespace {

constexpr char kClipboardMarkerMime[] = "application/x-gxde-barrier-clipboard";

const char* const kTextMimeTypes[] = {
    "text/plain;charset=utf-8",
    "text/plain;charset=UTF-8",
    "UTF8_STRING",
    "text/plain",
    "TEXT",
    "STRING",
};

const char* const kHtmlMimeTypes[] = {
    "text/html",
    "application/x-moz-nativehtml",
};

const char* const kImageMimeTypes[] = {
    "image/png",
    "image/jpeg",
    "image/jpg",
    "image/bmp",
    "image/x-bmp",
};

bool isOneOfMimeTypes(const char* mime, const char* const* list, std::size_t count)
{
    for (std::size_t i = 0; i < count; ++i) {
        if (std::strcmp(mime, list[i]) == 0)
            return true;
    }
    return false;
}

bool isTextMimeType(const char* mime)
{
    return isOneOfMimeTypes(mime, kTextMimeTypes,
                            sizeof(kTextMimeTypes) / sizeof(kTextMimeTypes[0]));
}

bool isHtmlMimeType(const char* mime)
{
    return isOneOfMimeTypes(mime, kHtmlMimeTypes,
                            sizeof(kHtmlMimeTypes) / sizeof(kHtmlMimeTypes[0]));
}

bool isImageMimeType(const char* mime)
{
    return isOneOfMimeTypes(mime, kImageMimeTypes,
                            sizeof(kImageMimeTypes) / sizeof(kImageMimeTypes[0]));
}

std::string chooseMimeType(const std::vector<std::string>& offered,
                           const char* const* preference, std::size_t count)
{
    for (std::size_t i = 0; i < count; ++i) {
        if (std::find(offered.begin(), offered.end(), preference[i]) != offered.end())
            return preference[i];
    }
    return {};
}

void writeClipboardDataAndClose(int fd, std::string data)
{
    std::size_t offset = 0;
    while (offset < data.size()) {
        const ssize_t written = write(fd, data.data() + offset, data.size() - offset);
        if (written < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (written == 0)
            break;
        offset += static_cast<std::size_t>(written);
    }
    close(fd);
}

void appendBigEndian32(std::string& out, std::uint32_t value)
{
    out.push_back(static_cast<char>((value >> 24) & 0xffu));
    out.push_back(static_cast<char>((value >> 16) & 0xffu));
    out.push_back(static_cast<char>((value >> 8) & 0xffu));
    out.push_back(static_cast<char>(value & 0xffu));
}

bool readBigEndian32(const std::string& data, std::size_t& offset, std::uint32_t& value)
{
    if (offset > data.size() || data.size() - offset < 4)
        return false;
    const auto* bytes = reinterpret_cast<const unsigned char*>(data.data() + offset);
    value = (static_cast<std::uint32_t>(bytes[0]) << 24)
            | (static_cast<std::uint32_t>(bytes[1]) << 16)
            | (static_cast<std::uint32_t>(bytes[2]) << 8)
            | static_cast<std::uint32_t>(bytes[3]);
    offset += 4;
    return true;
}

std::string encodeClipboardRawMimes(
        const std::vector<std::pair<std::string, std::string>>& entries)
{
    std::string out;
    appendBigEndian32(out, static_cast<std::uint32_t>(entries.size()));
    for (const auto& entry : entries) {
        appendBigEndian32(out, static_cast<std::uint32_t>(entry.first.size()));
        out.append(entry.first);
        appendBigEndian32(out, static_cast<std::uint32_t>(entry.second.size()));
        out.append(entry.second);
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> decodeClipboardRawMimes(const std::string& blob)
{
    std::vector<std::pair<std::string, std::string>> entries;
    std::size_t offset = 0;
    std::uint32_t count = 0;
    if (!readBigEndian32(blob, offset, count) || count > 64)
        return entries;

    for (std::uint32_t i = 0; i < count; ++i) {
        std::uint32_t mimeLength = 0;
        std::uint32_t dataLength = 0;
        if (!readBigEndian32(blob, offset, mimeLength) || mimeLength > 4096
            || mimeLength > blob.size() - offset)
            return {};
        std::string mime(blob.data() + offset, mimeLength);
        offset += mimeLength;

        if (!readBigEndian32(blob, offset, dataLength) || dataLength > blob.size() - offset)
            return {};
        std::string data(blob.data() + offset, dataLength);
        offset += dataLength;
        entries.emplace_back(std::move(mime), std::move(data));
    }
    return entries;
}

struct Probe {
    bool output = false;
    bool seat = false;
    bool capture = false;
    bool virtualPointer = false;
    bool virtualKeyboard = false;
    bool dataControl = false;
    std::uint32_t dataControlVersion = 0;
};

void probeGlobal(void* data, wl_registry*, std::uint32_t, const char* interface, std::uint32_t version)
{
    auto* probe = static_cast<Probe*>(data);
    if (!interface)
        return;
    if (std::strcmp(interface, wl_output_interface.name) == 0)
        probe->output = true;
    else if (std::strcmp(interface, wl_seat_interface.name) == 0)
        probe->seat = true;
    else if (std::strcmp(interface, hyprland_input_capture_manager_v1_interface.name) == 0)
        probe->capture = true;
    else if (std::strcmp(interface, zwlr_virtual_pointer_manager_v1_interface.name) == 0)
        probe->virtualPointer = true;
    else if (std::strcmp(interface, zwp_virtual_keyboard_manager_v1_interface.name) == 0)
        probe->virtualKeyboard = true;
    else if (std::strcmp(interface, zwlr_data_control_manager_v1_interface.name) == 0) {
        probe->dataControl = true;
        probe->dataControlVersion = version;
    }
}

void probeGlobalRemove(void*, wl_registry*, std::uint32_t)
{
}

void seatCapabilities(void*, wl_seat*, std::uint32_t)
{
}

void seatName(void*, wl_seat*, const char*)
{
}

const wl_seat_listener kSeatListener = {
    seatCapabilities,
    seatName,
};

std::uint32_t monotonicMs()
{
    using namespace std::chrono;
    return static_cast<std::uint32_t>(
            duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

} // namespace

int WaylandScreen::OutputInfo::logicalWidth() const
{
    if (!hasMode || modeWidth <= 0)
        return 1;
    const int s = scale > 0 ? scale : 1;
    const bool rotated = transform == 1 || transform == 3 || transform == 5 || transform == 7;
    return std::max(1, (rotated ? modeHeight : modeWidth) / s);
}

int WaylandScreen::OutputInfo::logicalHeight() const
{
    if (!hasMode || modeHeight <= 0)
        return 1;
    const int s = scale > 0 ? scale : 1;
    const bool rotated = transform == 1 || transform == 3 || transform == 5 || transform == 7;
    return std::max(1, (rotated ? modeWidth : modeHeight) / s);
}

bool WaylandScreen::shouldUse(bool isPrimary)
{
    const char* forced = std::getenv("BARRIER_PLATFORM");
    if (forced && std::strcmp(forced, "x11") == 0)
        return false;

    if (!forced || std::strcmp(forced, "wayland") != 0) {
        const char* sessionType = std::getenv("XDG_SESSION_TYPE");
        const bool waylandSession = std::getenv("WAYLAND_DISPLAY") != nullptr
                || (sessionType && std::strcmp(sessionType, "wayland") == 0);
        if (!waylandSession)
            return false;
    }

    const bool supported = isSupported(isPrimary);
    if (forced && std::strcmp(forced, "wayland") == 0 && !supported) {
        LOG((CLOG_WARN "BARRIER_PLATFORM=wayland requested but required flakewm/Wayland protocols are unavailable"));
    }
    return supported;
}

bool WaylandScreen::isSupported(bool isPrimary)
{
    wl_display* display = wl_display_connect(nullptr);
    if (!display)
        return false;

    Probe probe;
    wl_registry* registry = wl_display_get_registry(display);
    if (!registry) {
        wl_display_disconnect(display);
        return false;
    }

    static const wl_registry_listener listener = { probeGlobal, probeGlobalRemove };
    wl_registry_add_listener(registry, &listener, &probe);
    const bool ok = wl_display_roundtrip(display) >= 0;
    wl_display_disconnect(display);

    if (!ok || !probe.output || !probe.seat || !probe.dataControl
        || probe.dataControlVersion < 2)
        return false;

    if (isPrimary)
        return probe.capture;

    return probe.virtualPointer && probe.virtualKeyboard;
}

WaylandScreen::WaylandScreen(bool isPrimary, IEventQueue* events)
    : PlatformScreen(events),
      m_primary(isPrimary),
      m_events(events),
      m_isOnScreen(isPrimary)
{
    initialize();
    if (!m_valid)
        cleanup();
}

WaylandScreen::~WaylandScreen()
{
    cleanup();
}

void WaylandScreen::initialize()
{
    m_display = wl_display_connect(nullptr);
    if (!m_display) {
        LOG((CLOG_NOTE "Wayland backend: cannot connect to Wayland display"));
        return;
    }

    m_registry = wl_display_get_registry(m_display);
    if (!m_registry)
        return;

    // libwayland only stores the pointer to the listener table; it must
    // outlive the proxy. A local listener table would dangle after this
    // function returns and later dispatch would jump to a stack address.
    static const wl_registry_listener registryListener = { registryGlobal,
                                                           registryGlobalRemove };
    wl_registry_add_listener(m_registry, &registryListener, this);

    if (wl_display_roundtrip(m_display) < 0) {
        LOG((CLOG_NOTE "Wayland backend: registry roundtrip failed"));
        return;
    }

    if (m_primary) {
        if (!m_captureManager) {
            LOG((CLOG_NOTE "Wayland backend: hyprland_input_capture_manager_v1 is not advertised"));
            return;
        }
    } else {
        if (!m_seat || !m_virtualPointerManager || !m_virtualKeyboardManager) {
            LOG((CLOG_NOTE "Wayland backend: virtual pointer/keyboard or seat is not advertised"));
            return;
        }
    }

    if (!m_seat || !m_dataControlManager) {
        LOG((CLOG_NOTE "Wayland backend: clipboard data-control or seat is not advertised"));
        return;
    }

    m_keyState = new WaylandKeyState(this, m_events);
    m_keyState->updateKeyMap();
    m_keyState->updateKeyState();

    m_events->registerTypeOnce(m_reconfigureEvent, "waylandReconfigure");
    m_events->adoptHandler(m_reconfigureEvent, getEventTarget(),
                           new TMethodEventJob<WaylandScreen>(this,
                                                              &WaylandScreen::handleReconfigureEvent));
    m_reconfigureHandlerInstalled = true;
    m_events->adoptHandler(Event::kSystem, m_events->getSystemTarget(),
                           new TMethodEventJob<WaylandScreen>(this,
                                                              &WaylandScreen::handleSystemEvent));
    m_systemHandlerInstalled = true;

    if (m_primary) {
        initCapture();
        if (!m_captureSession || !m_ei || !m_eiBackendSet) {
            LOG((CLOG_NOTE "Wayland backend: failed to create input capture session"));
            return;
        }
    } else {
        initVirtualInput();
        if (!m_virtualPointer || !m_virtualKeyboard) {
            LOG((CLOG_NOTE "Wayland backend: failed to create virtual input devices"));
            return;
        }
    }

    updateShape();

    m_buffer = new WaylandEventQueueBuffer(
            m_display,
            [this]() {
                std::vector<int> fds;
                if (m_ei)
                    fds.push_back(ei_get_fd(m_ei));
                for (const ClipboardRead& read : m_clipboardReads) {
                    if (read.fd >= 0)
                        fds.push_back(read.fd);
                }
                return fds;
            },
            m_events);
    m_events->adoptBuffer(m_buffer);
    m_bufferAdopted = true;

    initClipboard();
    if (!m_dataControlDevice) {
        LOG((CLOG_NOTE "Wayland backend: failed to create clipboard device"));
        return;
    }

    m_valid = true;
    LOG((CLOG_INFO "Wayland input backend active (%s)",
         m_primary ? "flakewm server capture" : "wlr virtual input client"));
}

void WaylandScreen::cleanup()
{
    if (m_bufferAdopted) {
        m_events->adoptBuffer(nullptr);
        m_bufferAdopted = false;
        m_buffer = nullptr;
    }

    if (m_events && m_systemHandlerInstalled) {
        m_events->removeHandler(Event::kSystem, m_events->getSystemTarget());
        m_systemHandlerInstalled = false;
    }
    if (m_events && m_reconfigureHandlerInstalled) {
        m_events->removeHandler(m_reconfigureEvent, getEventTarget());
        m_reconfigureHandlerInstalled = false;
    }

    cleanupClipboard();

    if (m_primary && m_captureActive)
        releaseCapture(-1.0, -1.0);

    if (m_virtualPointer) {
        zwlr_virtual_pointer_v1_destroy(m_virtualPointer);
        m_virtualPointer = nullptr;
    }
    if (m_virtualKeyboard) {
        zwp_virtual_keyboard_v1_destroy(m_virtualKeyboard);
        m_virtualKeyboard = nullptr;
    }

    // The capture session is destroyed together with the Wayland connection.
    // Sending the destructor request would require version 2 of the protocol,
    // which is not guaranteed on every tested compositor.

    if (m_keyState) {
        delete m_keyState;
        m_keyState = nullptr;
    }

    if (m_pointer) {
        ei_device_unref(m_pointer);
        m_pointer = nullptr;
    }
    if (m_keyboard) {
        ei_device_unref(m_keyboard);
        m_keyboard = nullptr;
    }
    if (m_absPointer) {
        ei_device_unref(m_absPointer);
        m_absPointer = nullptr;
    }
    for (ei_device* device : m_devices)
        ei_device_unref(device);
    m_devices.clear();

    if (m_eiSeat) {
        ei_seat_unref(m_eiSeat);
        m_eiSeat = nullptr;
    }
    if (m_ei) {
        ei_unref(m_ei);
        m_ei = nullptr;
    }
    m_eiBackendSet = false;

    if (m_display) {
        wl_display_flush(m_display);
        wl_display_disconnect(m_display);
        m_display = nullptr;
    }

    m_registry = nullptr;
    m_seat = nullptr;
    m_captureManager = nullptr;
    m_captureSession = nullptr;
    m_virtualPointerManager = nullptr;
    m_virtualKeyboardManager = nullptr;
    m_outputs.clear();
    m_scrollRemainder.clear();
    m_valid = false;
}

void WaylandScreen::initCapture()
{
    if (!m_captureManager)
        return;

    m_ei = ei_new_receiver(nullptr);
    if (m_ei)
        ei_configure_name(m_ei, "gxde-cooperation");

    m_captureSession =
            hyprland_input_capture_manager_v1_create_session(m_captureManager, "gxde-cooperation");
    if (!m_captureSession)
        return;

    // See initialize(): the listener table must have static lifetime.
    static const hyprland_input_capture_v1_listener listener = {
        captureEisFd,
        captureDisabled,
        captureActivated,
        captureDeactivated,
    };
    hyprland_input_capture_v1_add_listener(m_captureSession, &listener, this);

    // The compositor sends the EIS fd right after create_session.
    wl_display_roundtrip(m_display);
}

void WaylandScreen::initVirtualInput()
{
    if (!m_seat || !m_virtualPointerManager || !m_virtualKeyboardManager)
        return;

    m_virtualPointer =
            zwlr_virtual_pointer_manager_v1_create_virtual_pointer(m_virtualPointerManager, m_seat);
    m_virtualKeyboard =
            zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(m_virtualKeyboardManager, m_seat);

    uploadKeymap();
}

void WaylandScreen::uploadKeymap()
{
    if (!m_virtualKeyboard || !m_keyState)
        return;

    const std::string keymap = m_keyState->keymapString();
    if (keymap.empty()) {
        LOG((CLOG_WARN "Wayland backend: empty XKB keymap, virtual keyboard left without keymap"));
        return;
    }

    char path[] = "/tmp/gxde-barrier-keymap-XXXXXX";
    const int fd = mkstemp(path);
    if (fd < 0) {
        LOG((CLOG_WARN "Wayland backend: cannot create keymap file: %s", strerror(errno)));
        return;
    }
    unlink(path);

    std::string data = keymap;
    data.push_back('\0');
    std::size_t written = 0;
    while (written < data.size()) {
        const ssize_t n = write(fd, data.data() + written, data.size() - written);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            LOG((CLOG_WARN "Wayland backend: cannot write keymap: %s", strerror(errno)));
            close(fd);
            return;
        }
        written += static_cast<std::size_t>(n);
    }
    lseek(fd, 0, SEEK_SET);

    zwp_virtual_keyboard_v1_keymap(m_virtualKeyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd,
                                   static_cast<std::uint32_t>(data.size()));
    // The compositor reads the fd asynchronously; keep it open until a
    // roundtrip has flushed the request.
    wl_display_roundtrip(m_display);
    close(fd);
}

void WaylandScreen::initClipboard()
{
    if (!m_dataControlManager || !m_seat)
        return;

    m_dataControlDevice =
            zwlr_data_control_manager_v1_get_data_device(m_dataControlManager, m_seat);
    if (!m_dataControlDevice)
        return;

    static const zwlr_data_control_device_v1_listener listener = {
        dataControlDataOffer,
        dataControlSelection,
        dataControlFinished,
        dataControlPrimarySelection,
    };
    zwlr_data_control_device_v1_add_listener(m_dataControlDevice, &listener, this);

    // Fetch the current selection (and primary selection) right away.
    wl_display_roundtrip(m_display);
    processClipboardReads(0);
}

void WaylandScreen::cleanupClipboard()
{
    for (ClipboardRead& read : m_clipboardReads) {
        if (read.fd >= 0)
            close(read.fd);
    }
    m_clipboardReads.clear();

    for (auto& entry : m_pendingOffers) {
        if (entry.first)
            zwlr_data_control_offer_v1_destroy(entry.first);
        delete entry.second;
    }
    m_pendingOffers.clear();

    for (ClipboardID id = 0; id < kClipboardEnd; ++id)
        destroyClipboardSource(id);

    if (m_dataControlDevice) {
        zwlr_data_control_device_v1_destroy(m_dataControlDevice);
        m_dataControlDevice = nullptr;
    }
    if (m_dataControlManager) {
        zwlr_data_control_manager_v1_destroy(m_dataControlManager);
        m_dataControlManager = nullptr;
    }
}

void WaylandScreen::dataControlDataOffer(void* data, zwlr_data_control_device_v1*,
                                         zwlr_data_control_offer_v1* offer)
{
    auto* screen = static_cast<WaylandScreen*>(data);
    if (!offer)
        return;

    auto* state = new DataOfferState;
    state->offer = offer;
    screen->m_pendingOffers[offer] = state;

    static const zwlr_data_control_offer_v1_listener listener = {
        dataOfferOffer,
    };
    zwlr_data_control_offer_v1_add_listener(offer, &listener, state);
}

void WaylandScreen::dataControlSelection(void* data, zwlr_data_control_device_v1*,
                                         zwlr_data_control_offer_v1* offer)
{
    static_cast<WaylandScreen*>(data)->handleClipboardSelection(offer, kClipboardClipboard);
}

void WaylandScreen::dataControlFinished(void* data, zwlr_data_control_device_v1*)
{
    (void)data;
    LOG((CLOG_NOTE "Wayland backend: clipboard data-control device finished"));
}

void WaylandScreen::dataControlPrimarySelection(void* data, zwlr_data_control_device_v1*,
                                                zwlr_data_control_offer_v1* offer)
{
    static_cast<WaylandScreen*>(data)->handleClipboardSelection(offer, kClipboardSelection);
}

void WaylandScreen::dataOfferOffer(void* data, zwlr_data_control_offer_v1*, const char* mime)
{
    auto* state = static_cast<DataOfferState*>(data);
    if (state && mime)
        state->mimes.emplace_back(mime);
}

void WaylandScreen::dataSourceSend(void* data, zwlr_data_control_source_v1*,
                                   const char* mime, std::int32_t fd)
{
    auto* state = static_cast<DataSourceState*>(data);
    if (state && state->screen)
        state->screen->serveClipboardSource(state, mime, fd);
    else
        close(fd);
}

void WaylandScreen::dataSourceCancelled(void* data, zwlr_data_control_source_v1*)
{
    auto* state = static_cast<DataSourceState*>(data);
    if (!state)
        return;

    WaylandScreen* screen = state->screen;
    if (screen && state->id < kClipboardEnd
        && screen->m_clipboardSources[state->id] == state) {
        screen->m_clipboardSources[state->id] = nullptr;
    }
    if (screen)
        screen->destroySourceState(state);
}

void WaylandScreen::handleClipboardSelection(zwlr_data_control_offer_v1* offer, ClipboardID id)
{
    if (id >= kClipboardEnd)
        return;

    DataOfferState* state = nullptr;
    if (offer) {
        auto it = m_pendingOffers.find(offer);
        if (it != m_pendingOffers.end()) {
            state = it->second;
            m_pendingOffers.erase(it);
        }
    }

    // No offer means there is no selection owner. Notify Barrier with an
    // empty clipboard. Our own sources always contain the marker MIME, so a
    // null offer cannot be an echo of a clipboard we published.
    if (!offer) {
        destroyClipboardSource(id);
        cancelClipboardReads(id);
        resetClipboardCache(id, nextClipboardTime());
        sendClipboardGrabbed(id);
        wl_display_flush(m_display);
        return;
    }

    if (!state) {
        LOG((CLOG_WARN "Wayland backend: clipboard selection has unknown offer"));
        zwlr_data_control_offer_v1_destroy(offer);
        return;
    }

    const std::vector<std::string> mimes = state->mimes;
    const bool ownSelection =
            std::find(mimes.begin(), mimes.end(), kClipboardMarkerMime) != mimes.end();

    if (ownSelection) {
        // Echo of a selection published by setClipboard(). The source keeps
        // serving it; do not report it back to Barrier as a local grab.
        zwlr_data_control_offer_v1_destroy(offer);
        delete state;
        return;
    }

    destroyClipboardSource(id);
    cancelClipboardReads(id);
    resetClipboardCache(id, nextClipboardTime());
    sendClipboardGrabbed(id);
    LOG((CLOG_DEBUG "Wayland backend: local clipboard %d selection (%zu MIME types)",
         id, mimes.size()));

    const std::string textMime = chooseMimeType(
            mimes, kTextMimeTypes, sizeof(kTextMimeTypes) / sizeof(kTextMimeTypes[0]));
    if (!textMime.empty())
        startClipboardRead(offer, id, textMime.c_str(), IClipboard::kText);

    const std::string htmlMime = chooseMimeType(
            mimes, kHtmlMimeTypes, sizeof(kHtmlMimeTypes) / sizeof(kHtmlMimeTypes[0]));
    if (!htmlMime.empty())
        startClipboardRead(offer, id, htmlMime.c_str(), IClipboard::kHTML);

    const std::string imageMime = chooseMimeType(
            mimes, kImageMimeTypes, sizeof(kImageMimeTypes) / sizeof(kImageMimeTypes[0]));
    if (!imageMime.empty())
        startClipboardRead(offer, id, imageMime.c_str(), IClipboard::kBitmap);

    if (textMime.empty() && htmlMime.empty() && imageMime.empty()) {
        LOG((CLOG_WARN "Wayland backend: clipboard selection has no supported MIME type"));
    }

    // The receive requests were queued above. Once the compositor has
    // processed them the offer is no longer needed.
    zwlr_data_control_offer_v1_destroy(offer);
    delete state;
    wl_display_flush(m_display);
}

void WaylandScreen::startClipboardRead(zwlr_data_control_offer_v1* offer, ClipboardID id,
                                       const char* mime, IClipboard::EFormat format)
{
    if (!offer || !mime)
        return;

    int fds[2];
    if (pipe(fds) != 0) {
        LOG((CLOG_WARN "Wayland backend: cannot create clipboard pipe: %s", strerror(errno)));
        return;
    }

    const int flags = fcntl(fds[0], F_GETFL);
    if (flags < 0 || fcntl(fds[0], F_SETFL, flags | O_NONBLOCK) < 0) {
        LOG((CLOG_WARN "Wayland backend: cannot make clipboard pipe non-blocking: %s",
             strerror(errno)));
        close(fds[0]);
        close(fds[1]);
        return;
    }

    zwlr_data_control_offer_v1_receive(offer, mime, fds[1]);
    close(fds[1]);

    ClipboardRead read;
    read.fd = fds[0];
    read.id = id;
    read.format = format;
    read.mime = mime;
    m_clipboardReads.push_back(std::move(read));
}

void WaylandScreen::cancelClipboardReads(ClipboardID id)
{
    for (auto it = m_clipboardReads.begin(); it != m_clipboardReads.end();) {
        if (it->id == id) {
            if (it->fd >= 0)
                close(it->fd);
            it = m_clipboardReads.erase(it);
        } else {
            ++it;
        }
    }
}

void WaylandScreen::processClipboardReads(int timeoutMs)
{
    if (m_clipboardReads.empty())
        return;

    const auto deadline = std::chrono::steady_clock::now()
            + std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : 0);

    while (!m_clipboardReads.empty()) {
        std::vector<pollfd> pfds;
        pfds.reserve(m_clipboardReads.size());
        for (const ClipboardRead& entry : m_clipboardReads)
            pfds.push_back({ entry.fd, POLLIN, 0 });

        int waitMs = 0;
        if (timeoutMs > 0) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                break;
            waitMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                              deadline - now).count());
            if (waitMs < 0)
                waitMs = 0;
        }

        const int ret = poll(pfds.data(), pfds.size(), waitMs);
        if (ret < 0) {
            if (errno == EINTR)
                continue;
            break;
        }
        if (ret == 0)
            break;

        for (const pollfd& pfd : pfds) {
            if (pfd.revents == 0)
                continue;
            auto it = std::find_if(m_clipboardReads.begin(), m_clipboardReads.end(),
                                   [&](const ClipboardRead& entry) { return entry.fd == pfd.fd; });
            if (it == m_clipboardReads.end())
                continue;

            bool complete = false;
            bool discard = false;
            char buffer[65536];
            for (;;) {
                const ssize_t size = ::read(it->fd, buffer, sizeof(buffer));
                if (size > 0) {
                    it->data.append(buffer, static_cast<std::size_t>(size));
                } else if (size == 0) {
                    complete = true;
                    break;
                } else if (errno == EINTR) {
                    continue;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                } else {
                    complete = true;
                    discard = true;
                    break;
                }
            }

            if (complete) {
                const ClipboardID id = it->id;
                const IClipboard::EFormat format = it->format;
                const std::string mime = it->mime;
                std::string data;
                if (!discard)
                    data = std::move(it->data);
                const int fd = it->fd;
                m_clipboardReads.erase(it);
                close(fd);
                if (!discard)
                    applyClipboardFormat(id, format, mime, data);
            }
        }

        if (timeoutMs <= 0)
            break;
    }

    if (timeoutMs > 0 && !m_clipboardReads.empty()) {
        // Do not let a misbehaving selection owner block Barrier forever.
        for (ClipboardRead& entry : m_clipboardReads)
            close(entry.fd);
        m_clipboardReads.clear();
    }
}

void WaylandScreen::applyClipboardFormat(ClipboardID id, IClipboard::EFormat format,
                                         const std::string& mime, const std::string& data)
{
    if (id >= kClipboardEnd)
        return;

    if (format == IClipboard::kText) {
        m_localClipboard[id].hasText = true;
        m_localClipboard[id].text = data;
    } else if (format == IClipboard::kHTML) {
        m_localClipboard[id].hasHtml = true;
        m_localClipboard[id].html = data;
    } else if (format == IClipboard::kBitmap) {
        m_localClipboard[id].hasImage = false;
        m_localClipboard[id].image.clear();
        m_localClipboard[id].rawMimes.clear();
        if (!mime.empty())
            m_localClipboard[id].rawMimes.emplace_back(mime, data);
        std::string dib = waylandClipboardImageToBmpDib(data);
        if (!dib.empty()) {
            m_localClipboard[id].hasImage = true;
            m_localClipboard[id].image = std::move(dib);
        } else {
            LOG((CLOG_WARN "Wayland backend: failed to convert clipboard image MIME %s",
                 mime.c_str()));
        }
        LOG((CLOG_DEBUG "Wayland backend: read clipboard %d image MIME %s (%zu -> %zu bytes)",
             id, mime.c_str(), data.size(), m_localClipboard[id].image.size()));
        rebuildClipboardCache(id);
        return;
    } else {
        return;
    }
    LOG((CLOG_DEBUG "Wayland backend: read clipboard %d format %d (%zu bytes)",
         id, static_cast<int>(format), data.size()));
    rebuildClipboardCache(id);
}

void WaylandScreen::rebuildClipboardCache(ClipboardID id)
{
    if (id >= kClipboardEnd)
        return;

    UInt32 time = m_localClipboard[id].time;
    if (time == 0)
        time = nextClipboardTime();

    if (!m_clipboard[id].open(time))
        return;
    m_clipboard[id].empty();
    if (m_localClipboard[id].hasText)
        m_clipboard[id].add(IClipboard::kText, m_localClipboard[id].text);
    if (m_localClipboard[id].hasHtml)
        m_clipboard[id].add(IClipboard::kHTML, m_localClipboard[id].html);
    if (m_localClipboard[id].hasImage)
        m_clipboard[id].add(IClipboard::kBitmap, m_localClipboard[id].image);
    if (!m_localClipboard[id].rawMimes.empty()) {
        m_clipboard[id].add(IClipboard::kRawMime,
                            encodeClipboardRawMimes(m_localClipboard[id].rawMimes));
    }
    m_clipboard[id].close();
}

void WaylandScreen::resetClipboardCache(ClipboardID id, UInt32 time)
{
    if (id >= kClipboardEnd)
        return;

    m_localClipboard[id] = LocalClipboardState();
    m_localClipboard[id].time = time;
    if (m_clipboard[id].open(time)) {
        m_clipboard[id].empty();
        m_clipboard[id].close();
    }
}

UInt32 WaylandScreen::nextClipboardTime()
{
    do {
        ++m_clipboardSerial;
    } while (m_clipboardSerial == 0);
    return m_clipboardSerial;
}

void WaylandScreen::sendClipboardGrabbed(ClipboardID id)
{
    auto* info = static_cast<IScreen::ClipboardInfo*>(malloc(sizeof(IScreen::ClipboardInfo)));
    if (!info)
        return;
    info->m_id = id;
    info->m_sequenceNumber = m_sequenceNumber;
    sendEvent(m_events->forClipboard().clipboardGrabbed(), info);
}

void WaylandScreen::createClipboardSource(ClipboardID id, const IClipboard* clipboard)
{
    if (!m_dataControlManager || !m_dataControlDevice || id >= kClipboardEnd)
        return;

    cancelClipboardReads(id);
    const UInt32 time = nextClipboardTime();
    m_localClipboard[id] = LocalClipboardState();
    m_localClipboard[id].time = time;

    if (clipboard) {
        if (!IClipboard::copy(&m_clipboard[id], clipboard, time)) {
            LOG((CLOG_WARN "Wayland backend: failed to copy clipboard data"));
            return;
        }
    } else if (m_clipboard[id].open(time)) {
        m_clipboard[id].empty();
        m_clipboard[id].close();
    }

    auto* state = new DataSourceState;
    state->screen = this;
    state->id = id;
    if (m_clipboard[id].open(time)) {
        if (m_clipboard[id].has(IClipboard::kText)) {
            state->hasText = true;
            state->text = m_clipboard[id].get(IClipboard::kText);
        }
        if (m_clipboard[id].has(IClipboard::kHTML)) {
            state->hasHtml = true;
            state->html = m_clipboard[id].get(IClipboard::kHTML);
        }
        if (m_clipboard[id].has(IClipboard::kBitmap)) {
            std::string bmp = waylandClipboardBmpDibToBmpFile(
                    m_clipboard[id].get(IClipboard::kBitmap));
            if (!bmp.empty()) {
                state->hasImage = true;
                state->image = std::move(bmp);
            }
        }
        if (m_clipboard[id].has(IClipboard::kRawMime)) {
            const auto raw = decodeClipboardRawMimes(
                    m_clipboard[id].get(IClipboard::kRawMime));
            for (const auto& entry : raw) {
                if (isImageMimeType(entry.first.c_str()) && !entry.second.empty())
                    state->rawMimes.emplace(entry.first, entry.second);
            }
        }
        m_clipboard[id].close();
    }

    state->source = zwlr_data_control_manager_v1_create_data_source(m_dataControlManager);
    if (!state->source) {
        LOG((CLOG_WARN "Wayland backend: failed to create clipboard data source"));
        delete state;
        return;
    }

    static const zwlr_data_control_source_v1_listener listener = {
        dataSourceSend,
        dataSourceCancelled,
    };
    zwlr_data_control_source_v1_add_listener(state->source, &listener, state);

    auto offer = [state](const char* mime) {
        zwlr_data_control_source_v1_offer(state->source, mime);
    };
    if (state->hasText) {
        for (const char* mime : kTextMimeTypes)
            offer(mime);
    }
    if (state->hasHtml) {
        for (const char* mime : kHtmlMimeTypes)
            offer(mime);
    }
    for (const auto& entry : state->rawMimes)
        offer(entry.first.c_str());
    if (state->hasImage) {
        if (state->rawMimes.find("image/bmp") == state->rawMimes.end())
            offer("image/bmp");
        if (state->rawMimes.find("image/x-bmp") == state->rawMimes.end())
            offer("image/x-bmp");
    }
    LOG((CLOG_DEBUG "Wayland backend: publishing clipboard %d "
                    "(text=%d html=%d image=%d raw=%zu)",
         id, state->hasText ? 1 : 0, state->hasHtml ? 1 : 0,
         state->hasImage ? 1 : 0, state->rawMimes.size()));
    // Marker used to recognise the echo of our own selection.
    offer(kClipboardMarkerMime);

    if (id == kClipboardClipboard)
        zwlr_data_control_device_v1_set_selection(m_dataControlDevice, state->source);
    else
        zwlr_data_control_device_v1_set_primary_selection(m_dataControlDevice, state->source);

    DataSourceState* old = m_clipboardSources[id];
    m_clipboardSources[id] = state;
    if (old)
        destroySourceState(old);
    wl_display_flush(m_display);
}

void WaylandScreen::destroyClipboardSource(ClipboardID id)
{
    if (id >= kClipboardEnd)
        return;
    DataSourceState* state = m_clipboardSources[id];
    m_clipboardSources[id] = nullptr;
    destroySourceState(state);
}

void WaylandScreen::destroySourceState(DataSourceState* state)
{
    if (!state)
        return;
    if (state->source) {
        zwlr_data_control_source_v1_destroy(state->source);
        state->source = nullptr;
    }
    delete state;
}

void WaylandScreen::serveClipboardSource(DataSourceState* state, const char* mime, int fd)
{
    if (fd < 0)
        return;
    if (!state || !mime) {
        close(fd);
        return;
    }

    std::string data;
    const auto raw = state->rawMimes.find(mime);
    if (raw != state->rawMimes.end()) {
        data = raw->second;
    } else if (std::strcmp(mime, kClipboardMarkerMime) == 0) {
        data = "1";
    } else if (isTextMimeType(mime)) {
        data = state->text;
    } else if (isHtmlMimeType(mime)) {
        data = state->html;
    } else if (isImageMimeType(mime)) {
        data = state->image;
    }

    std::thread(writeClipboardDataAndClose, fd, std::move(data)).detach();
}

void* WaylandScreen::getEventTarget() const
{
    return const_cast<WaylandScreen*>(this);
}

bool WaylandScreen::getClipboard(ClipboardID id, IClipboard* clipboard) const
{
    if (!clipboard || id >= kClipboardEnd)
        return false;

    auto* self = const_cast<WaylandScreen*>(this);
    if (!self->m_clipboardReads.empty())
        self->processClipboardReads(500);
    return IClipboard::copy(clipboard, &m_clipboard[id]);
}

void WaylandScreen::getShape(SInt32& x, SInt32& y, SInt32& width, SInt32& height) const
{
    x = 0;
    y = 0;
    width = std::max(1, m_w);
    height = std::max(1, m_h);
}

void WaylandScreen::getCursorPos(SInt32& x, SInt32& y) const
{
    x = static_cast<SInt32>(m_cursorX);
    y = static_cast<SInt32>(m_cursorY);
}

void WaylandScreen::reconfigure(UInt32 activeSides)
{
    m_pendingActiveSides.store(activeSides);
    if (m_events) {
        Event event(m_reconfigureEvent, getEventTarget(), nullptr);
        m_events->addEvent(event);
    }
}

void WaylandScreen::warpCursor(SInt32 x, SInt32 y)
{
    m_cursorX = x;
    m_cursorY = y;
    if (m_primary && m_captureActive && !m_isOnScreen)
        releaseCapture(x, y);
}

UInt32 WaylandScreen::registerHotKey(KeyID, KeyModifierMask)
{
    return 0;
}

void WaylandScreen::unregisterHotKey(UInt32)
{
}

void WaylandScreen::fakeInputBegin()
{
}

void WaylandScreen::fakeInputEnd()
{
}

SInt32 WaylandScreen::getJumpZoneSize() const
{
    return 1;
}

bool WaylandScreen::isAnyMouseButtonDown(UInt32&) const
{
    return false;
}

void WaylandScreen::getCursorCenter(SInt32& x, SInt32& y) const
{
    x = static_cast<SInt32>(std::max(1, m_w) / 2);
    y = static_cast<SInt32>(std::max(1, m_h) / 2);
}

void WaylandScreen::fakeMouseButton(ButtonID button, bool press)
{
    if (m_primary || !m_isOnScreen || !m_virtualPointer)
        return;

    uint32_t code = 0;
    switch (button) {
    case kButtonLeft: code = BTN_LEFT; break;
    case kButtonMiddle: code = BTN_MIDDLE; break;
    case kButtonRight: code = BTN_RIGHT; break;
    case kButtonExtra0: code = BTN_SIDE; break;
    case kButtonExtra1: code = BTN_EXTRA; break;
    default: return;
    }

    zwlr_virtual_pointer_v1_button(m_virtualPointer, monotonicMs(), code,
                                   press ? WL_POINTER_BUTTON_STATE_PRESSED
                                         : WL_POINTER_BUTTON_STATE_RELEASED);
    zwlr_virtual_pointer_v1_frame(m_virtualPointer);
    wl_display_flush(m_display);
}

void WaylandScreen::fakeMouseMove(SInt32 x, SInt32 y)
{
    m_cursorX = x;
    m_cursorY = y;
    if (m_primary || !m_virtualPointer)
        return;

    if (!m_isOnScreen)
        return;

    const std::uint32_t w = static_cast<std::uint32_t>(std::max(1, m_w));
    const std::uint32_t h = static_cast<std::uint32_t>(std::max(1, m_h));
    const std::uint32_t px = static_cast<std::uint32_t>(std::clamp(x, 0, std::max(0, m_w - 1)));
    const std::uint32_t py = static_cast<std::uint32_t>(std::clamp(y, 0, std::max(0, m_h - 1)));
    zwlr_virtual_pointer_v1_motion_absolute(m_virtualPointer, monotonicMs(), px, py, w, h);
    zwlr_virtual_pointer_v1_frame(m_virtualPointer);
    wl_display_flush(m_display);
}

void WaylandScreen::fakeMouseRelativeMove(SInt32 dx, SInt32 dy) const
{
    if (m_primary || !m_isOnScreen || !m_virtualPointer)
        return;

    zwlr_virtual_pointer_v1_motion(m_virtualPointer, monotonicMs(),
                                   wl_fixed_from_double(dx), wl_fixed_from_double(dy));
    zwlr_virtual_pointer_v1_frame(m_virtualPointer);
    wl_display_flush(m_display);
}

void WaylandScreen::fakeMouseWheel(SInt32 xDelta, SInt32 yDelta) const
{
    if (m_primary || !m_isOnScreen || !m_virtualPointer)
        return;

    auto sendAxis = [this](uint32_t axis, int delta) {
        if (delta == 0)
            return;
        // Barrier uses multiples of 120 per wheel notch, the same convention
        // as wl_pointer.axis_discrete. libei/Barrier and Wayland use opposite
        // signs, so negate here (same behaviour as the previous EIS backend).
        const int steps = -delta / 120;
        if (steps == 0)
            return;
        zwlr_virtual_pointer_v1_axis_discrete(m_virtualPointer, monotonicMs(), axis,
                                              wl_fixed_from_double(steps * 15.0), steps);
    };

    sendAxis(WL_POINTER_AXIS_HORIZONTAL_SCROLL, xDelta);
    sendAxis(WL_POINTER_AXIS_VERTICAL_SCROLL, yDelta);
    zwlr_virtual_pointer_v1_frame(m_virtualPointer);
    wl_display_flush(m_display);
}

void WaylandScreen::fakeKey(std::uint32_t keycode, bool isDown)
{
    if (m_primary || !m_isOnScreen || !m_virtualKeyboard)
        return;

    if (m_keyState)
        m_keyState->updateXkbState(keycode + 8, isDown);

    zwp_virtual_keyboard_v1_key(m_virtualKeyboard, monotonicMs(), keycode,
                                isDown ? WL_KEYBOARD_KEY_STATE_PRESSED
                                       : WL_KEYBOARD_KEY_STATE_RELEASED);
    wl_display_flush(m_display);
}

void WaylandScreen::enable()
{
}

void WaylandScreen::disable()
{
    if (m_primary && m_captureActive)
        releaseCapture(-1.0, -1.0);
}

void WaylandScreen::enter()
{
    LOG((CLOG_DEBUG "Wayland backend: enter (primary=%d captureActive=%d)",
         m_primary ? 1 : 0, m_captureActive ? 1 : 0));
    m_isOnScreen = true;
    if (m_primary) {
        if (m_captureActive)
            releaseCapture(m_cursorX, m_cursorY);
        m_activationPending = false;
    } else {
        fakeMouseMove(static_cast<SInt32>(m_cursorX), static_cast<SInt32>(m_cursorY));
    }
}

bool WaylandScreen::leave()
{
    LOG((CLOG_DEBUG "Wayland backend: leave (primary=%d captureActive=%d)",
         m_primary ? 1 : 0, m_captureActive ? 1 : 0));
    m_isOnScreen = false;
    if (m_primary)
        m_activationPending = false;
    return true;
}

bool WaylandScreen::setClipboard(ClipboardID id, const IClipboard* clipboard)
{
    if (id >= kClipboardEnd || !m_dataControlDevice)
        return false;

    createClipboardSource(id, clipboard);
    return m_clipboardSources[id] != nullptr;
}

void WaylandScreen::checkClipboards()
{
    if (!m_clipboardReads.empty())
        processClipboardReads(1000);
}

void WaylandScreen::openScreensaver(bool)
{
}

void WaylandScreen::closeScreensaver()
{
}

void WaylandScreen::screensaver(bool)
{
}

void WaylandScreen::resetOptions()
{
}

void WaylandScreen::setOptions(const OptionsList&)
{
}

void WaylandScreen::setSequenceNumber(UInt32 seqNum)
{
    m_sequenceNumber = seqNum;
}

bool WaylandScreen::isPrimary() const
{
    return m_primary;
}

void WaylandScreen::handleSystemEvent(const Event&, void*)
{
    if (!m_display)
        return;

    wl_display_dispatch_pending(m_display);

    const bool skipEis = m_primary && m_activationPending && m_isOnScreen;
    if (m_ei && !skipEis) {
        ei_dispatch(m_ei);
        ei_event* event = nullptr;
        while ((event = ei_get_event(m_ei)) != nullptr) {
            handleEiEvent(event);
            ei_event_unref(event);
        }
    }

    processClipboardReads(0);
    wl_display_flush(m_display);
}

void WaylandScreen::updateButtons()
{
}

IKeyState* WaylandScreen::getKeyState() const
{
    return m_keyState;
}

void WaylandScreen::sendEvent(Event::Type type, void* data)
{
    if (m_events)
        m_events->addEvent(Event(type, getEventTarget(), data));
}

void WaylandScreen::handleReconfigureEvent(const Event&, void*)
{
    m_activeSides = m_pendingActiveSides.load();
    if (m_primary)
        updateBarriers();
}

void WaylandScreen::updateShape()
{
    int minX = INT_MAX;
    int minY = INT_MAX;
    int maxX = INT_MIN;
    int maxY = INT_MIN;

    for (const OutputInfo& output : m_outputs) {
        if (!output.hasMode)
            continue;
        const int w = output.logicalWidth();
        const int h = output.logicalHeight();
        if (w <= 0 || h <= 0)
            continue;
        minX = std::min(minX, output.x);
        minY = std::min(minY, output.y);
        maxX = std::max(maxX, output.x + w);
        maxY = std::max(maxY, output.y + h);
    }

    if (minX == INT_MAX) {
        m_layoutX = 0;
        m_layoutY = 0;
        m_w = 1;
        m_h = 1;
        return;
    }

    const int newW = std::max(1, maxX - minX);
    const int newH = std::max(1, maxY - minY);
    const bool changed = minX != m_layoutX || minY != m_layoutY
            || newW != m_w || newH != m_h;

    m_layoutX = minX;
    m_layoutY = minY;
    m_w = newW;
    m_h = newH;

    if (m_cursorX < 0 || m_cursorX >= m_w || m_cursorY < 0 || m_cursorY >= m_h) {
        m_cursorX = m_w / 2.0;
        m_cursorY = m_h / 2.0;
    }

    if (changed)
        sendShapeChanged();
}

void WaylandScreen::sendShapeChanged()
{
    sendEvent(m_events->forIScreen().shapeChanged());
}

bool WaylandScreen::isOuterEdge(const OutputInfo& output, int side) const
{
    const int ow = output.logicalWidth();
    const int oh = output.logicalHeight();

    for (const OutputInfo& other : m_outputs) {
        if (&other == &output || !other.hasMode)
            continue;
        const int x2 = other.x + other.logicalWidth();
        const int y2 = other.y + other.logicalHeight();
        const bool verticalOverlap = other.y < output.y + oh && output.y < y2;
        const bool horizontalOverlap = other.x < output.x + ow && output.x < x2;

        switch (side) {
        case kLeft:
            if (x2 == output.x && verticalOverlap)
                return false;
            break;
        case kRight:
            if (other.x == output.x + ow && verticalOverlap)
                return false;
            break;
        case kTop:
            if (y2 == output.y && horizontalOverlap)
                return false;
            break;
        case kBottom:
            if (other.y == output.y + oh && horizontalOverlap)
                return false;
            break;
        default:
            break;
        }
    }
    return true;
}

void WaylandScreen::updateBarriers()
{
    if (!m_primary || !m_captureSession)
        return;

    hyprland_input_capture_v1_clear_barriers(m_captureSession);
    m_nextBarrierId = 1;

    for (const OutputInfo& output : m_outputs) {
        if (!output.hasMode)
            continue;
        const int ow = output.logicalWidth();
        const int oh = output.logicalHeight();
        if (ow <= 0 || oh <= 0)
            continue;

        auto addBarrier = [this](int side, int x1, int y1, int x2, int y2) {
            if ((m_activeSides & (1u << side)) == 0)
                return;
            const uint32_t id = m_nextBarrierId++;
            hyprland_input_capture_v1_add_barrier(
                    m_captureSession, 0, id,
                    static_cast<std::uint32_t>(x1), static_cast<std::uint32_t>(y1),
                    static_cast<std::uint32_t>(x2), static_cast<std::uint32_t>(y2));
        };

        // A barrier must be a whole outer edge of exactly one output.
        if (isOuterEdge(output, kLeft)) {
            addBarrier(kLeft, output.x, output.y,
                       output.x, output.y + oh - 1);
        }
        if (isOuterEdge(output, kRight)) {
            addBarrier(kRight, output.x + ow, output.y,
                       output.x + ow, output.y + oh - 1);
        }
        if (isOuterEdge(output, kTop)) {
            addBarrier(kTop, output.x, output.y,
                       output.x + ow - 1, output.y);
        }
        if (isOuterEdge(output, kBottom)) {
            addBarrier(kBottom, output.x, output.y + oh,
                       output.x + ow - 1, output.y + oh);
        }
    }

    hyprland_input_capture_v1_enable(m_captureSession);
    m_captureEnabled = true;
    wl_display_flush(m_display);
}

void WaylandScreen::releaseCapture(double localX, double localY)
{
    if (!m_captureSession || !m_captureActive)
        return;

    const bool warp = localX >= 0.0 && localY >= 0.0;
    hyprland_input_capture_v1_release(
            m_captureSession, m_activationId,
            warp ? wl_fixed_from_double(toGlobalX(localX)) : wl_fixed_from_double(-1.0),
            warp ? wl_fixed_from_double(toGlobalY(localY)) : wl_fixed_from_double(-1.0));

    m_captureActive = false;
    m_activationPending = false;
    wl_display_flush(m_display);
}

void WaylandScreen::registryGlobal(void* data, wl_registry* registry, std::uint32_t name,
                                   const char* interface, std::uint32_t version)
{
    auto* screen = static_cast<WaylandScreen*>(data);
    if (!interface)
        return;

    if (std::strcmp(interface, wl_output_interface.name) == 0) {
        screen->m_outputs.emplace_back();
        OutputInfo& info = screen->m_outputs.back();
        info.screen = screen;
        info.globalName = name;
        info.output = static_cast<wl_output*>(
                wl_registry_bind(registry, name, &wl_output_interface, std::min(version, 2u)));
        info.listener = { outputGeometry, outputMode, outputDone, outputScale, nullptr, nullptr };
        wl_output_add_listener(info.output, &info.listener, &info);
    } else if (std::strcmp(interface, wl_seat_interface.name) == 0) {
        if (!screen->m_seat) {
            screen->m_seat = static_cast<wl_seat*>(
                    wl_registry_bind(registry, name, &wl_seat_interface, 1));
            wl_seat_add_listener(screen->m_seat, &kSeatListener, screen);
        }
    } else if (std::strcmp(interface, hyprland_input_capture_manager_v1_interface.name) == 0) {
        if (screen->m_primary && !screen->m_captureManager) {
            screen->m_captureManager = static_cast<hyprland_input_capture_manager_v1*>(
                    wl_registry_bind(registry, name, &hyprland_input_capture_manager_v1_interface,
                                     std::min(version, 2u)));
        }
    } else if (std::strcmp(interface, zwlr_virtual_pointer_manager_v1_interface.name) == 0) {
        if (!screen->m_primary && !screen->m_virtualPointerManager) {
            screen->m_virtualPointerManager = static_cast<zwlr_virtual_pointer_manager_v1*>(
                    wl_registry_bind(registry, name, &zwlr_virtual_pointer_manager_v1_interface,
                                     std::min(version, 1u)));
        }
    } else if (std::strcmp(interface, zwp_virtual_keyboard_manager_v1_interface.name) == 0) {
        if (!screen->m_primary && !screen->m_virtualKeyboardManager) {
            screen->m_virtualKeyboardManager = static_cast<zwp_virtual_keyboard_manager_v1*>(
                    wl_registry_bind(registry, name, &zwp_virtual_keyboard_manager_v1_interface,
                                     std::min(version, 1u)));
        }
    } else if (std::strcmp(interface, zwlr_data_control_manager_v1_interface.name) == 0) {
        if (!screen->m_dataControlManager) {
            screen->m_dataControlManager = static_cast<zwlr_data_control_manager_v1*>(
                    wl_registry_bind(registry, name, &zwlr_data_control_manager_v1_interface,
                                     std::min(version, 2u)));
        }
    }
}

void WaylandScreen::registryGlobalRemove(void* data, wl_registry*, std::uint32_t name)
{
    auto* screen = static_cast<WaylandScreen*>(data);
    for (auto it = screen->m_outputs.begin(); it != screen->m_outputs.end(); ++it) {
        if (it->globalName == name) {
            if (it->output)
                wl_output_destroy(it->output);
            screen->m_outputs.erase(it);
            screen->updateShape();
            if (screen->m_primary)
                screen->updateBarriers();
            return;
        }
    }
}

void WaylandScreen::outputGeometry(void* data, wl_output*, std::int32_t x, std::int32_t y,
                                   std::int32_t, std::int32_t, std::int32_t, const char*,
                                   const char*, std::int32_t transform)
{
    auto* info = static_cast<OutputInfo*>(data);
    info->x = x;
    info->y = y;
    info->transform = transform;
}

void WaylandScreen::outputMode(void* data, wl_output*, std::uint32_t flags,
                               std::int32_t width, std::int32_t height, std::int32_t)
{
    auto* info = static_cast<OutputInfo*>(data);
    if (flags & WL_OUTPUT_MODE_CURRENT) {
        info->modeWidth = width;
        info->modeHeight = height;
        info->hasMode = width > 0 && height > 0;
    }
}

void WaylandScreen::outputDone(void* data, wl_output*)
{
    auto* info = static_cast<OutputInfo*>(data);
    info->done = true;
    if (!info->screen)
        return;
    info->screen->updateShape();
    if (info->screen->m_primary)
        info->screen->updateBarriers();
}

void WaylandScreen::outputScale(void* data, wl_output*, std::int32_t factor)
{
    auto* info = static_cast<OutputInfo*>(data);
    info->scale = factor > 0 ? factor : 1;
}

void WaylandScreen::captureEisFd(void* data, hyprland_input_capture_v1*, std::int32_t fd)
{
    auto* screen = static_cast<WaylandScreen*>(data);
    if (!screen->m_ei) {
        close(fd);
        return;
    }
    if (screen->m_eiBackendSet) {
        close(fd);
        return;
    }
    const int rc = ei_setup_backend_fd(screen->m_ei, fd);
    if (rc < 0) {
        LOG((CLOG_WARN "Wayland backend: ei_setup_backend_fd failed: %s", strerror(-rc)));
    } else {
        screen->m_eiBackendSet = true;
        LOG((CLOG_DEBUG "Wayland backend: EIS fd %d connected", fd));
        // Kick off libei's initial handshake. Without this the EIS socket may
        // only be writable and our event loop never sees the server reply.
        ei_dispatch(screen->m_ei);
    }
}

void WaylandScreen::captureDisabled(void* data, hyprland_input_capture_v1*)
{
    auto* screen = static_cast<WaylandScreen*>(data);
    screen->m_captureEnabled = false;
    screen->m_captureActive = false;
    screen->m_activationPending = false;
    if (screen->m_captureSession) {
        // The compositor may disable the session for a lock screen or an
        // output layout change. Keep the session armed; barriers are rebuilt
        // from the wl_output updates that follow a layout change.
        hyprland_input_capture_v1_enable(screen->m_captureSession);
        screen->m_captureEnabled = true;
        wl_display_flush(screen->m_display);
    }
}

void WaylandScreen::captureActivated(void* data, hyprland_input_capture_v1*,
                                     std::uint32_t activationId, wl_fixed_t x, wl_fixed_t y,
                                     std::uint32_t)
{
    auto* screen = static_cast<WaylandScreen*>(data);
    LOG((CLOG_INFO "Wayland backend: capture activated id=%u at %.1f,%.1f (onScreen=%d)",
         activationId, wl_fixed_to_double(x), wl_fixed_to_double(y),
         screen->m_isOnScreen ? 1 : 0));
    screen->m_captureActive = true;
    screen->m_activationPending = true;
    screen->m_activationId = activationId;
    screen->m_cursorX = screen->toLocalX(wl_fixed_to_double(x));
    screen->m_cursorY = screen->toLocalY(wl_fixed_to_double(y));

    if (screen->m_isOnScreen) {
        // Let the server's edge logic see the pointer at the edge and switch
        // to the adjacent client. EIS events are held back until leave().
        const SInt32 px = static_cast<SInt32>(std::clamp(screen->m_cursorX, 0.0,
                                                         std::max(0.0, screen->m_w - 1.0)));
        const SInt32 py = static_cast<SInt32>(std::clamp(screen->m_cursorY, 0.0,
                                                         std::max(0.0, screen->m_h - 1.0)));
        screen->sendEvent(screen->m_events->forIPrimaryScreen().motionOnPrimary(),
                          MotionInfo::alloc(px, py));
    }
}

void WaylandScreen::captureDeactivated(void* data, hyprland_input_capture_v1*,
                                       std::uint32_t)
{
    auto* screen = static_cast<WaylandScreen*>(data);
    screen->m_captureActive = false;
    screen->m_activationPending = false;
}

void WaylandScreen::addDevice(ei_device* device)
{
    if (!device)
        return;

    if (std::find(m_devices.begin(), m_devices.end(), device) == m_devices.end())
        m_devices.push_back(ei_device_ref(device));

    if (!m_pointer
        && ei_device_has_capability(device, EI_DEVICE_CAP_POINTER)
        && ei_device_has_capability(device, EI_DEVICE_CAP_BUTTON)
        && ei_device_has_capability(device, EI_DEVICE_CAP_SCROLL)) {
        m_pointer = ei_device_ref(device);
    }

    if (!m_keyboard && ei_device_has_capability(device, EI_DEVICE_CAP_KEYBOARD)) {
        m_keyboard = ei_device_ref(device);
        ei_keymap* keymap = ei_device_keyboard_get_keymap(device);
        if (keymap && ei_keymap_get_type(keymap) == EI_KEYMAP_TYPE_XKB) {
            const int fd = ei_keymap_get_fd(keymap);
            const std::size_t len = ei_keymap_get_size(keymap);
            m_keyState->init(fd, len);
        } else {
            LOG((CLOG_NOTE "Wayland backend: EIS keyboard device has no XKB keymap, using default"));
            m_keyState->initDefaultKeymap();
        }
        m_keyState->updateKeyMap();
        m_keyState->updateKeyState();
    }

    if (!m_absPointer
        && ei_device_has_capability(device, EI_DEVICE_CAP_POINTER_ABSOLUTE)
        && ei_device_has_capability(device, EI_DEVICE_CAP_BUTTON)
        && ei_device_has_capability(device, EI_DEVICE_CAP_SCROLL)) {
        m_absPointer = ei_device_ref(device);
    }

    LOG((CLOG_DEBUG "Wayland backend: EIS device %s added",
         ei_device_get_name(device) ? ei_device_get_name(device) : "?"));
}

void WaylandScreen::removeDevice(ei_device* device)
{
    if (!device)
        return;

    if (device == m_pointer) {
        ei_device_unref(m_pointer);
        m_pointer = nullptr;
    }
    if (device == m_keyboard) {
        ei_device_unref(m_keyboard);
        m_keyboard = nullptr;
    }
    if (device == m_absPointer) {
        ei_device_unref(m_absPointer);
        m_absPointer = nullptr;
    }

    for (auto it = m_devices.begin(); it != m_devices.end(); ++it) {
        if (*it == device) {
            ei_device_unref(device);
            m_devices.erase(it);
            break;
        }
    }
}

void WaylandScreen::handleEiEvent(ei_event* event)
{
    const ei_event_type type = ei_event_get_type(event);
    LOG((CLOG_DEBUG2 "Wayland backend: EIS event %s", ei_event_type_to_string(type)));
    switch (type) {
    case EI_EVENT_CONNECT:
        LOG((CLOG_DEBUG "Wayland backend: EIS connected"));
        break;
    case EI_EVENT_SEAT_ADDED: {
        if (!m_eiSeat) {
            m_eiSeat = ei_seat_ref(ei_event_get_seat(event));
            ei_seat_bind_capabilities(m_eiSeat,
                                      EI_DEVICE_CAP_POINTER,
                                      EI_DEVICE_CAP_POINTER_ABSOLUTE,
                                      EI_DEVICE_CAP_KEYBOARD,
                                      EI_DEVICE_CAP_BUTTON,
                                      EI_DEVICE_CAP_SCROLL,
                                      nullptr);
        }
        break;
    }
    case EI_EVENT_DEVICE_ADDED:
        if (ei_event_get_seat(event) == m_eiSeat)
            addDevice(ei_event_get_device(event));
        break;
    case EI_EVENT_DEVICE_REMOVED:
        removeDevice(ei_event_get_device(event));
        break;
    case EI_EVENT_SEAT_REMOVED:
        if (ei_event_get_seat(event) == m_eiSeat) {
            ei_seat_unref(m_eiSeat);
            m_eiSeat = nullptr;
        }
        break;
    case EI_EVENT_DISCONNECT:
        LOG((CLOG_NOTE "Wayland backend: EIS disconnected"));
        break;
    case EI_EVENT_KEYBOARD_MODIFIERS:
        if (m_keyState) {
            m_keyState->updateXkbStateFromModifiers(
                    ei_event_keyboard_get_xkb_mods_depressed(event),
                    ei_event_keyboard_get_xkb_mods_latched(event),
                    ei_event_keyboard_get_xkb_mods_locked(event),
                    ei_event_keyboard_get_xkb_group(event));
        }
        break;
    case EI_EVENT_KEYBOARD_KEY:
        onKeyEvent(event);
        break;
    case EI_EVENT_BUTTON_BUTTON:
        onButtonEvent(event);
        break;
    case EI_EVENT_POINTER_MOTION:
        onMotionEvent(event);
        break;
    case EI_EVENT_SCROLL_DISCRETE:
        onScrollDiscreteEvent(event);
        break;
    case EI_EVENT_SCROLL_DELTA:
        onScrollDeltaEvent(event);
        break;
    case EI_EVENT_FRAME:
    case EI_EVENT_DEVICE_PAUSED:
    case EI_EVENT_DEVICE_RESUMED:
    case EI_EVENT_DEVICE_START_EMULATING:
    case EI_EVENT_DEVICE_STOP_EMULATING:
    case EI_EVENT_POINTER_MOTION_ABSOLUTE:
    case EI_EVENT_SCROLL_STOP:
    case EI_EVENT_SCROLL_CANCEL:
    case EI_EVENT_TOUCH_DOWN:
    case EI_EVENT_TOUCH_UP:
    case EI_EVENT_TOUCH_MOTION:
    default:
        break;
    }
}

void WaylandScreen::onKeyEvent(ei_event* event)
{
    if (m_isOnScreen || !m_keyState)
        return;

    const std::uint32_t keycode = ei_event_keyboard_get_key(event);
    const std::uint32_t keyval = keycode + 8;
    const bool pressed = ei_event_keyboard_get_key_is_press(event);

    const KeyID keyid = m_keyState->mapKeyFromKeyval(keyval);
    m_keyState->updateXkbState(keyval, pressed);
    const KeyModifierMask mask = m_keyState->pollActiveModifiers();

    if (keyid != kKeyNone) {
        m_keyState->sendKeyEvent(getEventTarget(), pressed, false, keyid, mask, 1,
                                 static_cast<KeyButton>(keyval));
    }
}

void WaylandScreen::onButtonEvent(ei_event* event)
{
    if (m_isOnScreen || !m_keyState)
        return;

    ButtonID button = kButtonNone;
    switch (ei_event_button_get_button(event)) {
    case BTN_LEFT: button = kButtonLeft; break;
    case BTN_RIGHT: button = kButtonRight; break;
    case BTN_MIDDLE: button = kButtonMiddle; break;
    case BTN_SIDE: button = kButtonExtra0; break;
    case BTN_EXTRA: button = kButtonExtra1; break;
    default: break;
    }
    if (button == kButtonNone)
        return;

    const KeyModifierMask mask = m_keyState->pollActiveModifiers();
    const bool pressed = ei_event_button_get_is_press(event);
    sendEvent(pressed ? m_events->forIPrimaryScreen().buttonDown()
                      : m_events->forIPrimaryScreen().buttonUp(),
              ButtonInfo::alloc(button, mask));
}

void WaylandScreen::onMotionEvent(ei_event* event)
{
    if (m_isOnScreen)
        return;

    m_bufferDx += ei_event_pointer_get_dx(event);
    m_bufferDy += ei_event_pointer_get_dy(event);

    const auto dx = static_cast<SInt32>(m_bufferDx);
    const auto dy = static_cast<SInt32>(m_bufferDy);
    if (dx != 0 || dy != 0) {
        sendEvent(m_events->forIPrimaryScreen().motionOnSecondary(),
                  MotionInfo::alloc(dx, dy));
        m_bufferDx -= dx;
        m_bufferDy -= dy;
    }
}

void WaylandScreen::onScrollDiscreteEvent(ei_event* event)
{
    if (m_isOnScreen)
        return;

    const std::int32_t dx = ei_event_scroll_get_discrete_dx(event);
    const std::int32_t dy = ei_event_scroll_get_discrete_dy(event);
    sendEvent(m_events->forIPrimaryScreen().wheel(), WheelInfo::alloc(-dx, -dy));
}

void WaylandScreen::onScrollDeltaEvent(ei_event* event)
{
    if (m_isOnScreen)
        return;

    // libei scroll deltas are pixels; Barrier wheel values are multiples of
    // 120 per notch. InputLeap's libei backend uses 10 px == one notch.
    const double pixelToWheel = 120.0 / 10.0;
    ei_device* device = ei_event_get_device(event);
    auto& remainder = m_scrollRemainder[device];
    remainder.first += ei_event_scroll_get_dx(event);
    remainder.second += ei_event_scroll_get_dy(event);

    double wholeX = 0.0;
    double wholeY = 0.0;
    const double fracX = std::modf(remainder.first, &wholeX);
    const double fracY = std::modf(remainder.second, &wholeY);
    if (wholeX != 0.0 || wholeY != 0.0) {
        sendEvent(m_events->forIPrimaryScreen().wheel(),
                  WheelInfo::alloc(static_cast<std::int32_t>(-wholeX * pixelToWheel),
                                   static_cast<std::int32_t>(-wholeY * pixelToWheel)));
    }
    remainder.first = fracX;
    remainder.second = fracY;
}

std::uint32_t WaylandScreen::nowMs() const
{
    return monotonicMs();
}
