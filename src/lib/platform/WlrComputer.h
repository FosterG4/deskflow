/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#pragma once

#include "deskflow/PlatformComputer.h"

#include <cstdint>
#include <memory>
#include <string>

class Event;
class EventQueueTimer;
class IEventQueue;

//! Primary computer for Wayland compositors without an InputCapture portal
/*!
Implements server-side input capture with wlr-protocols instead of
xdg-desktop-portal InputCapture / libei:

 - one-pixel wlr-layer-shell surfaces pinned to the screen edges act as
   pointer barriers,
 - crossing a barrier locks the pointer (pointer-constraints) and grabs the
   keyboard (layer-shell exclusive keyboard interactivity), after which
   relative-pointer deltas, buttons, scroll and keys are forwarded to Deskflow,
 - input destined for the local screen is injected with wlr-virtual-pointer
   and virtual-keyboard.

It is only used for the primary (server) computer on compositors that
implement these protocols (niri, sway, Hyprland, ...).
*/
class WlrComputer : public PlatformComputer
{
public:
  struct Impl;

  WlrComputer(bool isPrimary, IEventQueue *events);
  ~WlrComputer() override;

  // IComputer overrides
  void *getEventTarget() const override;
  bool getClipboard(ClipboardID id, IClipboard *) const override;
  void getShape(std::int32_t &x, std::int32_t &y, std::int32_t &width, std::int32_t &height) const override;
  void getCursorPos(std::int32_t &x, std::int32_t &y) const override;

  // IPrimaryComputer overrides
  void reconfigure(std::uint32_t activeSides) override;
  std::uint32_t activeSides() override;
  void warpCursor(std::int32_t x, std::int32_t y) override;
  std::uint32_t registerHotKey(KeyID key, KeyModifierMask mask) override;
  void unregisterHotKey(std::uint32_t id) override;
  void fakeInputBegin() override;
  void fakeInputEnd() override;
  std::int32_t getJumpZoneSize() const override;
  bool isAnyMouseButtonDown(std::uint32_t &buttonID) const override;
  void getCursorCenter(std::int32_t &x, std::int32_t &y) const override;

  // ISecondaryComputer overrides
  void fakeMouseButton(ButtonID id, bool press) override;
  void fakeMouseMove(std::int32_t x, std::int32_t y) override;
  void fakeMouseRelativeMove(std::int32_t dx, std::int32_t dy) const override;
  void fakeMouseWheel(ScrollDelta delta) const override;
  void fakeKey(std::uint32_t keycode, bool isDown) const;

  // IPlatformComputer overrides
  void enable() override;
  void disable() override;
  void enter() override;
  bool canLeave() override;
  void leave() override;
  bool setClipboard(ClipboardID, const IClipboard *) override;
  void checkClipboards() override;
  void openScreensaver(bool notify) override;
  void closeScreensaver() override;
  void screensaver(bool activate) override;
  void resetOptions() override;
  void setOptions(const OptionsList &options) override;
  void setSequenceNumber(std::uint32_t seqNum) override;
  bool isPrimary() const override;

protected:
  // IPlatformComputer overrides
  void handleSystemEvent(const Event &event) override;
  void updateButtons() override;
  IKeyState *getKeyState() const override;
  std::string getSecureInputApp() const override;

private:
  IEventQueue *m_events = nullptr;
  std::unique_ptr<Impl> m_impl;
};
