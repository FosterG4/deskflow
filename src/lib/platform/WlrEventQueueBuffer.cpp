/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "platform/WlrEventQueueBuffer.h"

#include "base/Event.h"
#include "base/EventTypes.h"
#include "base/IEventQueue.h"
#include "base/Log.h"
#include "mt/Thread.h"

#include <cassert>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <wayland-client-core.h>

namespace deskflow {

WlrEventQueueBuffer::WlrEventQueueBuffer(wl_display *display, IEventQueue *events)
    : m_display{display},
      m_events{events}
{
  // We need a pipe to signal ourselves when addEvent() or setExtraFds() is called
  int pipefd[2];
  int result = pipe2(pipefd, O_NONBLOCK | O_CLOEXEC);
  assert(result == 0);
  (void)result;

  m_pipeRead = pipefd[0];
  m_pipeWrite = pipefd[1];
}

WlrEventQueueBuffer::~WlrEventQueueBuffer()
{
  if (m_pipeRead >= 0) {
    close(m_pipeRead);
  }
  if (m_pipeWrite >= 0) {
    close(m_pipeWrite);
  }
}

void WlrEventQueueBuffer::setExtraFds(std::vector<PollFd> fds)
{
  {
    std::scoped_lock lock{m_mutex};
    m_extraFds = std::move(fds);
  }
  // wake the poll() so it picks up the new descriptor set
  const char byte = 1;
  [[maybe_unused]] auto result = write(m_pipeWrite, &byte, 1);
}

void WlrEventQueueBuffer::waitForEvent(double msTimeout)
{
  Thread::testCancel();

  std::vector<PollFd> extras;
  {
    std::scoped_lock lock{m_mutex};
    extras = m_extraFds;
  }

  std::vector<struct pollfd> pfds(2 + extras.size());
  pfds[0].fd = wl_display_get_fd(m_display);
  pfds[0].events = POLLIN;
  pfds[1].fd = m_pipeRead;
  pfds[1].events = POLLIN;
  for (size_t i = 0; i < extras.size(); i++) {
    pfds[2 + i].fd = extras[i].fd;
    pfds[2 + i].events = extras[i].events;
  }

  const int timeout = (msTimeout < 0.0) ? -1 : static_cast<int>(1000.0 * msTimeout);

  // Take the Wayland read lock.  If the event queue is not empty yet,
  // dispatch what is pending and try again.
  int prepared = wl_display_prepare_read(m_display);
  while (prepared != 0) {
    if (wl_display_dispatch_pending(m_display) < 0) {
      LOG_ERR("wayland dispatch error: %s", strerror(errno));
      break;
    }
    prepared = wl_display_prepare_read(m_display);
  }

  if (prepared == 0) {
    if (wl_display_flush(m_display) < 0 && errno != EAGAIN) {
      LOG_ERR("wayland flush error: %s", strerror(errno));
    }
  }

  const int retval = (prepared == 0) ? poll(pfds.data(), pfds.size(), timeout) : poll(&pfds[1], 1, timeout);
  if (prepared == 0) {
    if (retval > 0 && (pfds[0].revents & (POLLIN | POLLERR | POLLHUP)) != 0) {
      if (wl_display_read_events(m_display) < 0) {
        LOG_ERR("wayland read error: %s", strerror(errno));
      }
      std::scoped_lock lock{m_mutex};
      m_queue.push({true, 0U});
    } else {
      wl_display_cancel_read(m_display);
    }
  }

  if (retval > 0 && (pfds[1].revents & POLLIN) != 0) {
    char buf[64];
    while (read(m_pipeRead, buf, sizeof(buf)) > 0) {
      // the pipe data does not matter, it only wakes us up
    }
  }

  if (retval > 0) {
    for (size_t i = 0; i < extras.size(); i++) {
      const short revents = pfds[2 + i].revents;
      if ((revents & (extras[i].events | POLLERR | POLLHUP)) != 0 && extras[i].callback) {
        auto callback = extras[i].callback;
        callback(revents);
      }
    }
  }
  Thread::testCancel();
}

IEventQueueBuffer::Type WlrEventQueueBuffer::getEvent(Event &event, uint32_t &dataID)
{
  std::scoped_lock lock{m_mutex};
  auto item = m_queue.front();
  m_queue.pop();

  // an event injected with addEvent(), hand out its data directly
  if (!item.first) {
    dataID = item.second;
    return IEventQueueBuffer::Type::User;
  }

  // libwayland has data for us; the computer dispatches it when it handles
  // this System event
  event = Event(EventTypes::System, m_events->getSystemTarget());
  return IEventQueueBuffer::Type::System;
}

bool WlrEventQueueBuffer::addEvent(uint32_t dataID)
{
  std::scoped_lock lock{m_mutex};
  m_queue.push({false, dataID});

  // tickle the pipe so the event loop wakes up
  const auto result = write(m_pipeWrite, "!", 1);
  (void)result;
  return true;
}

bool WlrEventQueueBuffer::isEmpty() const
{
  std::scoped_lock lock{m_mutex};
  return m_queue.empty();
}

} // namespace deskflow
