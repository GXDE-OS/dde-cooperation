// SPDX-FileCopyrightText: 2026 GXDE OS
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "base/IEventQueueBuffer.h"

#include <deque>
#include <functional>
#include <mutex>
#include <utility>
#include <vector>

struct wl_display;
class IEventQueue;

//! Event queue buffer for the Wayland backend.
/*!
Polls the Wayland display fd, the optional libei fd and a wakeup pipe. The
actual protocol dispatch is done from WaylandScreen::handleSystemEvent() so
that input events keep the same threading rules as the X11 backend.
*/
class WaylandEventQueueBuffer : public IEventQueueBuffer {
public:
    WaylandEventQueueBuffer(wl_display* display, std::function<std::vector<int>()> extraFds,
                            IEventQueue* events);
    ~WaylandEventQueueBuffer() override;

    void init() override {}
    void waitForEvent(double timeout) override;
    Type getEvent(Event& event, UInt32& dataID) override;
    bool addEvent(UInt32 dataID) override;
    bool isEmpty() const override;
    EventQueueTimer* newTimer(double duration, bool oneShot) const override;
    void deleteTimer(EventQueueTimer* timer) const override;

private:
    void enqueueSystem();

    wl_display* m_display = nullptr;
    std::function<std::vector<int>()> m_extraFds;
    IEventQueue* m_events = nullptr;
    int m_pipefd[2] { -1, -1 };
    mutable std::mutex m_mutex;
    std::deque<std::pair<bool, UInt32>> m_queue;
};
