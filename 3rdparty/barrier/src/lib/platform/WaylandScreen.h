// SPDX-FileCopyrightText: 2026 GXDE OS
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "barrier/Clipboard.h"
#include "barrier/PlatformScreen.h"
#include "barrier/KeyMap.h"

#include <wayland-client.h>
#include "hyprland-input-capture-v1-client-protocol.h"
#include "wlr-data-control-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"

#include <atomic>
#include <cstdint>
#include <list>
#include <map>
#include <string>
#include <utility>
#include <vector>

struct ei;
struct ei_seat;
struct ei_device;
struct ei_event;
class IEventQueue;
class WaylandKeyState;
class WaylandEventQueueBuffer;

//! Wayland/flakewm input backend.
/*!
Primary screen (barrier server): installs pointer barriers through flakewm's
hyprland_input_capture_v1 protocol and receives the captured input from the
compositor through an EIS receiver.

Secondary screen (barrier client): injects input through wlr virtual pointer
and virtual keyboard.

Both roles bridge the regular clipboard and primary selection through
zwlr_data_control_manager_v1.

The X11 backend is still selected when the compositor does not advertise the
required protocols.
*/
class WaylandScreen : public PlatformScreen {
public:
    static bool shouldUse(bool isPrimary);
    static bool isSupported(bool isPrimary);

    WaylandScreen(bool isPrimary, IEventQueue* events);
    ~WaylandScreen() override;

    bool isValid() const { return m_valid; }

    // IScreen overrides
    void* getEventTarget() const override;
    bool getClipboard(ClipboardID id, IClipboard* clipboard) const override;
    void getShape(SInt32& x, SInt32& y, SInt32& width, SInt32& height) const override;
    void getCursorPos(SInt32& x, SInt32& y) const override;

    // IPrimaryScreen overrides
    void reconfigure(UInt32 activeSides) override;
    void warpCursor(SInt32 x, SInt32 y) override;
    UInt32 registerHotKey(KeyID key, KeyModifierMask mask) override;
    void unregisterHotKey(UInt32 id) override;
    void fakeInputBegin() override;
    void fakeInputEnd() override;
    SInt32 getJumpZoneSize() const override;
    bool isAnyMouseButtonDown(UInt32& buttonID) const override;
    void getCursorCenter(SInt32& x, SInt32& y) const override;

    // ISecondaryScreen overrides
    void fakeMouseButton(ButtonID id, bool press) override;
    void fakeMouseMove(SInt32 x, SInt32 y) override;
    void fakeMouseRelativeMove(SInt32 dx, SInt32 dy) const override;
    void fakeMouseWheel(SInt32 xDelta, SInt32 yDelta) const override;

    // Key injection (called from WaylandKeyState::fakeKey()).
    void fakeKey(std::uint32_t keycode, bool isDown);

    // IPlatformScreen overrides
    void enable() override;
    void disable() override;
    void enter() override;
    bool leave() override;
    bool setClipboard(ClipboardID id, const IClipboard* clipboard) override;
    void checkClipboards() override;
    void openScreensaver(bool notify) override;
    void closeScreensaver() override;
    void screensaver(bool activate) override;
    void resetOptions() override;
    void setOptions(const OptionsList& options) override;
    void setSequenceNumber(UInt32 seqNum) override;
    bool isPrimary() const override;

protected:
    void handleSystemEvent(const Event& event, void* data) override;
    void updateButtons() override;
    IKeyState* getKeyState() const override;

private:
    struct OutputInfo {
        WaylandScreen* screen = nullptr;
        wl_output* output = nullptr;
        wl_output_listener listener {};
        std::uint32_t globalName = 0;
        int x = 0;
        int y = 0;
        int modeWidth = 0;
        int modeHeight = 0;
        int scale = 1;
        int transform = 0;
        bool hasMode = false;
        bool done = false;

        int logicalWidth() const;
        int logicalHeight() const;
    };

    struct ClipboardRead {
        int fd = -1;
        ClipboardID id = kClipboardClipboard;
        IClipboard::EFormat format = IClipboard::kText;
        std::string mime;
        std::string data;
    };

    struct DataOfferState {
        zwlr_data_control_offer_v1* offer = nullptr;
        std::vector<std::string> mimes;
    };

    struct DataSourceState {
        WaylandScreen* screen = nullptr;
        zwlr_data_control_source_v1* source = nullptr;
        ClipboardID id = kClipboardClipboard;
        bool hasText = false;
        bool hasHtml = false;
        bool hasImage = false;
        std::string text;
        std::string html;
        std::string image;
        std::map<std::string, std::string> rawMimes;
    };

    struct LocalClipboardState {
        bool hasText = false;
        bool hasHtml = false;
        bool hasImage = false;
        std::string text;
        std::string html;
        std::string image;
        std::vector<std::pair<std::string, std::string>> rawMimes;
        UInt32 time = 0;
    };

    void initialize();
    void cleanup();

    void initCapture();
    void initVirtualInput();
    void initClipboard();
    void cleanupClipboard();
    void uploadKeymap();

    // wayland callbacks
    static void registryGlobal(void* data, wl_registry* registry, std::uint32_t name,
                               const char* interface, std::uint32_t version);
    static void registryGlobalRemove(void* data, wl_registry* registry, std::uint32_t name);
    static void outputGeometry(void* data, wl_output* output, std::int32_t x, std::int32_t y,
                               std::int32_t physicalWidth, std::int32_t physicalHeight,
                               std::int32_t subpixel, const char* make, const char* model,
                               std::int32_t transform);
    static void outputMode(void* data, wl_output* output, std::uint32_t flags,
                           std::int32_t width, std::int32_t height, std::int32_t refresh);
    static void outputDone(void* data, wl_output* output);
    static void outputScale(void* data, wl_output* output, std::int32_t factor);

    static void captureEisFd(void* data, hyprland_input_capture_v1* session, std::int32_t fd);
    static void captureDisabled(void* data, hyprland_input_capture_v1* session);
    static void captureActivated(void* data, hyprland_input_capture_v1* session,
                                 std::uint32_t activationId, wl_fixed_t x, wl_fixed_t y,
                                 std::uint32_t barrierId);
    static void captureDeactivated(void* data, hyprland_input_capture_v1* session,
                                   std::uint32_t activationId);

    static void dataControlDataOffer(void* data, zwlr_data_control_device_v1* device,
                                     zwlr_data_control_offer_v1* offer);
    static void dataControlSelection(void* data, zwlr_data_control_device_v1* device,
                                     zwlr_data_control_offer_v1* offer);
    static void dataControlFinished(void* data, zwlr_data_control_device_v1* device);
    static void dataControlPrimarySelection(void* data, zwlr_data_control_device_v1* device,
                                            zwlr_data_control_offer_v1* offer);
    static void dataOfferOffer(void* data, zwlr_data_control_offer_v1* offer, const char* mime);
    static void dataSourceSend(void* data, zwlr_data_control_source_v1* source,
                               const char* mime, std::int32_t fd);
    static void dataSourceCancelled(void* data, zwlr_data_control_source_v1* source);

    void handleClipboardSelection(zwlr_data_control_offer_v1* offer, ClipboardID id);
    void startClipboardRead(zwlr_data_control_offer_v1* offer, ClipboardID id,
                            const char* mime, IClipboard::EFormat format);
    void cancelClipboardReads(ClipboardID id);
    void processClipboardReads(int timeoutMs);
    void applyClipboardFormat(ClipboardID id, IClipboard::EFormat format, const std::string& mime,
                              const std::string& data);
    void rebuildClipboardCache(ClipboardID id);
    void resetClipboardCache(ClipboardID id, UInt32 time);
    UInt32 nextClipboardTime();
    void sendClipboardGrabbed(ClipboardID id);
    void createClipboardSource(ClipboardID id, const IClipboard* clipboard);
    void destroyClipboardSource(ClipboardID id);
    void destroySourceState(DataSourceState* state);
    void serveClipboardSource(DataSourceState* state, const char* mime, int fd);

    void handleReconfigureEvent(const Event& event, void* data);
    void updateShape();
    void updateBarriers();
    void sendShapeChanged();
    void releaseCapture(double localX, double localY);
    bool isOuterEdge(const OutputInfo& output, int side) const;

    void handleEiEvent(ei_event* event);
    void addDevice(ei_device* device);
    void removeDevice(ei_device* device);
    void onKeyEvent(ei_event* event);
    void onButtonEvent(ei_event* event);
    void onMotionEvent(ei_event* event);
    void onScrollDiscreteEvent(ei_event* event);
    void onScrollDeltaEvent(ei_event* event);

    void sendEvent(Event::Type type, void* data = nullptr);
    std::uint32_t nowMs() const;
    double toLocalX(double globalX) const { return globalX - m_layoutX; }
    double toLocalY(double globalY) const { return globalY - m_layoutY; }
    double toGlobalX(double localX) const { return localX + m_layoutX; }
    double toGlobalY(double localY) const { return localY + m_layoutY; }

    Event::Type m_reconfigureEvent = Event::kUnknown;

    bool m_primary = false;
    bool m_valid = false;
    IEventQueue* m_events = nullptr;

    WaylandKeyState* m_keyState = nullptr;
    WaylandEventQueueBuffer* m_buffer = nullptr;

    wl_display* m_display = nullptr;
    wl_registry* m_registry = nullptr;
    wl_seat* m_seat = nullptr;

    hyprland_input_capture_manager_v1* m_captureManager = nullptr;
    hyprland_input_capture_v1* m_captureSession = nullptr;

    zwlr_virtual_pointer_manager_v1* m_virtualPointerManager = nullptr;
    zwlr_virtual_pointer_v1* m_virtualPointer = nullptr;
    zwp_virtual_keyboard_manager_v1* m_virtualKeyboardManager = nullptr;
    zwp_virtual_keyboard_v1* m_virtualKeyboard = nullptr;

    zwlr_data_control_manager_v1* m_dataControlManager = nullptr;
    zwlr_data_control_device_v1* m_dataControlDevice = nullptr;
    DataSourceState* m_clipboardSources[kClipboardEnd] { nullptr, nullptr };
    std::map<zwlr_data_control_offer_v1*, DataOfferState*> m_pendingOffers;
    std::vector<ClipboardRead> m_clipboardReads;
    LocalClipboardState m_localClipboard[kClipboardEnd];
    Clipboard m_clipboard[kClipboardEnd];
    UInt32 m_clipboardSerial = 0;

    ei* m_ei = nullptr;
    bool m_eiBackendSet = false;
    ei_seat* m_eiSeat = nullptr;
    ei_device* m_pointer = nullptr;
    ei_device* m_keyboard = nullptr;
    ei_device* m_absPointer = nullptr;
    std::vector<ei_device*> m_devices;

    std::list<OutputInfo> m_outputs;
    bool m_systemHandlerInstalled = false;
    bool m_reconfigureHandlerInstalled = false;
    bool m_bufferAdopted = false;

    std::atomic<UInt32> m_pendingActiveSides { 0 };
    UInt32 m_activeSides = 0;
    UInt32 m_nextBarrierId = 1;

    bool m_isOnScreen = true;
    bool m_captureEnabled = false;
    bool m_captureActive = false;
    bool m_activationPending = false;
    std::uint32_t m_activationId = 0;

    int m_layoutX = 0;
    int m_layoutY = 0;
    int m_w = 1;
    int m_h = 1;
    double m_cursorX = 0.0;
    double m_cursorY = 0.0;
    UInt32 m_sequenceNumber = 0;
    double m_bufferDx = 0.0;
    double m_bufferDy = 0.0;
    std::map<ei_device*, std::pair<double, double>> m_scrollRemainder;
};
