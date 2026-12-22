/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include "base/IEventQueueBuffer.h"

#include <functional>
#include <mutex>
#include <queue>
#include <utility>
#include <vector>

struct wl_display;
class IEventQueue;

namespace deskflow {

//! Event queue buffer for the wlr Wayland server backend
/*!
Polls the Wayland display together with a wake-up pipe.  Readable Wayland
events become a System event; the computer then calls
wl_display_dispatch_pending() to hand them to the protocol listeners.

Additional file descriptors (clipboard pipes, ...) can be added with
setExtraFds(); their callbacks run on the thread that drives the event loop.
*/
class WlrEventQueueBuffer : public IEventQueueBuffer
{
public:
  struct PollFd
  {
    int fd = -1;
    short events = 0;
    std::function<void(short)> callback;
  };

  WlrEventQueueBuffer(wl_display *display, IEventQueue *events);
  ~WlrEventQueueBuffer() override;

  //! Replace the set of extra file descriptors watched by the event loop
  void setExtraFds(std::vector<PollFd> fds);

  // IEventQueueBuffer overrides
  void init() override
  {
    // do nothing
  }
  void waitForEvent(double msTimeout) override;
  Type getEvent(Event &event, uint32_t &dataID) override;
  bool addEvent(uint32_t dataID) override;
  bool isEmpty() const override;

private:
  wl_display *m_display;
  IEventQueue *m_events;
  std::queue<std::pair<bool, uint32_t>> m_queue;
  std::vector<PollFd> m_extraFds;
  int m_pipeWrite = -1;
  int m_pipeRead = -1;

  mutable std::mutex m_mutex;
};

} // namespace deskflow
