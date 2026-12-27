// SPDX-FileCopyrightText: 2026 GXDE OS
// SPDX-License-Identifier: GPL-3.0-or-later

#include "platform/WaylandEventQueueBuffer.h"

#include "base/Event.h"
#include "base/IEventQueue.h"
#include "mt/Thread.h"

#include <wayland-client-core.h>

#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

class EventQueueTimer { };

WaylandEventQueueBuffer::WaylandEventQueueBuffer(wl_display* display,
                                                 std::function<std::vector<int>()> extraFds,
                                                 IEventQueue* events)
    : m_display(display), m_extraFds(std::move(extraFds)), m_events(events)
{
    if (pipe(m_pipefd) != 0) {
        m_pipefd[0] = m_pipefd[1] = -1;
        return;
    }

    for (int i = 0; i < 2; ++i) {
        const int flags = fcntl(m_pipefd[i], F_GETFL);
        if (flags >= 0)
            fcntl(m_pipefd[i], F_SETFL, flags | O_NONBLOCK);
    }
}

WaylandEventQueueBuffer::~WaylandEventQueueBuffer()
{
    if (m_pipefd[0] >= 0)
        close(m_pipefd[0]);
    if (m_pipefd[1] >= 0)
        close(m_pipefd[1]);
}

void WaylandEventQueueBuffer::enqueueSystem()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_queue.emplace_back(true, 0U);
}

void WaylandEventQueueBuffer::waitForEvent(double dtimeout)
{
    Thread::testCancel();

    // Wakeup pipe: drain it and let getEvent() return the queued user events.
    char buf[64];
    while (read(m_pipefd[0], buf, sizeof(buf)) > 0) {
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (!m_queue.empty())
            return;
    }

    if (m_display == nullptr)
        return;

    // Check for already pending Wayland events. libwayland requires reading the
    // events before they can be dispatched, and prepare_read() tells us whether
    // there is anything to wait for.
    if (wl_display_prepare_read(m_display) != 0) {
        // Pending events: let handleSystemEvent() dispatch them.
        enqueueSystem();
        return;
    }

    wl_display_flush(m_display);

    std::vector<pollfd> pfds;
    pfds.reserve(2 + (m_extraFds ? 4 : 0));
    pfds.push_back({ wl_display_get_fd(m_display), POLLIN, 0 });
    const int wlIndex = 0;

    const int firstExtraIndex = static_cast<int>(pfds.size());
    std::vector<int> extraFds = m_extraFds ? m_extraFds() : std::vector<int>();
    for (int fd : extraFds) {
        if (fd >= 0)
            pfds.push_back({ fd, POLLIN, 0 });
    }
    const int extraEndIndex = static_cast<int>(pfds.size());

    int pipeIndex = -1;
    if (m_pipefd[0] >= 0) {
        pipeIndex = static_cast<int>(pfds.size());
        pfds.push_back({ m_pipefd[0], POLLIN, 0 });
    }

    const int timeout = (dtimeout < 0.0)
            ? -1
            : static_cast<int>(1000.0 * dtimeout);
    int retval;
    do {
        retval = poll(pfds.data(), pfds.size(), timeout);
    } while (retval < 0 && errno == EINTR);

    if (retval <= 0) {
        wl_display_cancel_read(m_display);
        Thread::testCancel();
        return;
    }

    bool systemEvent = false;
    if (pfds[wlIndex].revents & (POLLIN | POLLERR | POLLHUP)) {
        if (wl_display_read_events(m_display) == 0)
            systemEvent = true;
    } else {
        wl_display_cancel_read(m_display);
    }

    for (int i = firstExtraIndex; i < extraEndIndex; ++i) {
        if (pfds[i].revents & (POLLIN | POLLERR | POLLHUP)) {
            systemEvent = true;
            break;
        }
    }

    if (pipeIndex >= 0 && (pfds[pipeIndex].revents & POLLIN)) {
        while (read(m_pipefd[0], buf, sizeof(buf)) > 0) {
        }
    }

    if (systemEvent)
        enqueueSystem();

    Thread::testCancel();
}

IEventQueueBuffer::Type WaylandEventQueueBuffer::getEvent(Event& event, UInt32& dataID)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_queue.empty())
        return kNone;

    const auto item = m_queue.front();
    m_queue.pop_front();

    if (item.first) {
        event = Event(Event::kSystem, m_events->getSystemTarget(), nullptr);
        return kSystem;
    }

    dataID = item.second;
    return kUser;
}

bool WaylandEventQueueBuffer::addEvent(UInt32 dataID)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_queue.emplace_back(false, dataID);
    }

    if (m_pipefd[1] >= 0) {
        const char wake = '!';
        const ssize_t ignored = write(m_pipefd[1], &wake, 1);
        (void) ignored;
    }
    return true;
}

bool WaylandEventQueueBuffer::isEmpty() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_queue.empty();
}

EventQueueTimer* WaylandEventQueueBuffer::newTimer(double, bool) const
{
    return new EventQueueTimer;
}

void WaylandEventQueueBuffer::deleteTimer(EventQueueTimer* timer) const
{
    delete timer;
}
