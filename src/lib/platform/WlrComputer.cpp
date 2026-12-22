/*
 * Deskflow -- mouse and keyboard sharing utility
 * SPDX-FileCopyrightText: (C) 2026 Deskflow Developers
 * SPDX-License-Identifier: GPL-2.0-only WITH LicenseRef-OpenSSL-Exception
 */

#include "platform/WlrComputer.h"

#include "base/DirectionTypes.h"
#include "base/Event.h"
#include "base/EventQueueTimer.h"
#include "base/EventTypes.h"
#include "base/IEventQueue.h"
#include "base/Log.h"
#include "deskflow/IPrimaryComputer.h"
#include "deskflow/KeyTypes.h"
#include "deskflow/MouseTypes.h"
#include "platform/EiClipboard.h"
#include "platform/EiKeyState.h"
#include "platform/WlrEventQueueBuffer.h"
#ifdef HAVE_LIBPORTAL_CLIPBOARD
#include "platform/PortalClipboard.h"
#endif

#include <QByteArray>

#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#include "ext-data-control-v1-client-protocol.h"
#include "keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"
#include "virtual-keyboard-unstable-v1-client-protocol.h"
#include "wlr-layer-shell-unstable-v1-client-protocol.h"
#include "wlr-virtual-pointer-unstable-v1-client-protocol.h"
#include "xdg-output-unstable-v1-client-protocol.h"

#include <algorithm>
#include <array>
#include <bit>
#include <bitset>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <sys/mman.h>
#include <time.h>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace {

std::uint32_t nowMs()
{
  struct timespec ts = {};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<std::uint32_t>(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
}

// One page is enough for every xkb keymap we have ever seen, and a fallback
// buffer keeps the memfd path simple.
int createShmFile(size_t size)
{
  int fd = memfd_create("deskflow-wayland", MFD_CLOEXEC);
  if (fd < 0) {
    return -1;
  }
  if (ftruncate(fd, static_cast<off_t>(size)) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}

constexpr int32_t kBarrierDepth = 64;
constexpr double kReleaseInset = 8.0;

constexpr std::uint32_t kBtnLeft = 0x110;
constexpr std::uint32_t kBtnRight = 0x111;
constexpr std::uint32_t kBtnMiddle = 0x112;
constexpr std::uint32_t kBtnExtra0 = 0x113;
constexpr std::uint32_t kBtnExtra1 = 0x114;

} // namespace

struct WlrComputer::Impl
{
  enum class Edge
  {
    Left,
    Right,
    Top,
    Bottom
  };

  struct Strip
  {
    int32_t x = 0;
    int32_t y = 0;
    int32_t w = 0;
    int32_t h = 0;
  };

  struct Output
  {
    Impl *impl = nullptr;
    std::uint32_t globalName = 0;
    wl_output *wlOutput = nullptr;
    zxdg_output_v1 *xdgOutput = nullptr;
    std::string name;
    int32_t x = 0;
    int32_t y = 0;
    int32_t w = 0;
    int32_t h = 0;
    bool hasLogical = false;
  };

  struct Barrier
  {
    Impl *impl = nullptr;
    Edge edge = Edge::Right;
    Output *output = nullptr;
    int32_t originX = 0;
    int32_t originY = 0;
    uint32_t width = 1;
    uint32_t height = 1;
    Strip strip;
    wl_surface *surface = nullptr;
    zwlr_layer_surface_v1 *layerSurface = nullptr;
    wl_buffer *buffer = nullptr;
    void *shmData = nullptr;
    size_t shmSize = 0;
    bool configured = false;
  };

  WlrComputer *q = nullptr;
  IEventQueue *events = nullptr;

  // Wayland globals
  wl_display *display = nullptr;
  wl_registry *registry = nullptr;
  wl_compositor *compositor = nullptr;
  wl_shm *shm = nullptr;
  wl_seat *seat = nullptr;
  wl_pointer *pointer = nullptr;
  wl_keyboard *keyboard = nullptr;
  zxdg_output_manager_v1 *xdgOutputManager = nullptr;
  zwlr_layer_shell_v1 *layerShell = nullptr;
  zwlr_virtual_pointer_manager_v1 *virtualPointerManager = nullptr;
  zwp_virtual_keyboard_manager_v1 *virtualKeyboardManager = nullptr;
  zwp_pointer_constraints_v1 *pointerConstraints = nullptr;
  zwp_relative_pointer_manager_v1 *relativePointerManager = nullptr;
  zwp_keyboard_shortcuts_inhibit_manager_v1 *shortcutInhibitManager = nullptr;

  // clipboard (ext-data-control-v1)
  struct DataOffer
  {
    ext_data_control_offer_v1 *proxy = nullptr;
    std::vector<std::string> mimes;
  };
  ext_data_control_manager_v1 *dataControlManager = nullptr;
  ext_data_control_device_v1 *dataControlDevice = nullptr;
  ext_data_control_source_v1 *dataSource = nullptr;
  std::vector<std::unique_ptr<DataOffer>> pendingOffers;
  std::unique_ptr<DataOffer> selectionOffer;
  bool ownSelection = false;
  bool initialized = false;
  std::unique_ptr<deskflow::EiClipboard> clipboardCache;
  size_t maximumClipboardSize = std::numeric_limits<size_t>::max();
  struct ClipboardReadRequest
  {
    std::string mime;
    IClipboard::Format format = IClipboard::Format::Text;
  };
  struct ClipboardReadJob
  {
    std::vector<ClipboardReadRequest> pending;
    std::vector<std::pair<IClipboard::Format, std::string>> results;
    QByteArray current;
    std::string currentMime;
    IClipboard::Format currentFormat = IClipboard::Format::Text;
    int fd = -1;
    size_t limit = 0;
  };
  struct ClipboardWriteJob
  {
    int fd = -1;
    std::string mime;
    QByteArray bytes;
    qsizetype written = 0;
  };
  ClipboardReadJob clipRead;
  std::vector<std::unique_ptr<ClipboardWriteJob>> clipWrites;
  deskflow::WlrEventQueueBuffer *queueBuffer = nullptr;

  zwlr_virtual_pointer_v1 *virtualPointer = nullptr;
  zwp_virtual_keyboard_v1 *virtualKeyboard = nullptr;
  bool virtualKeymapSent = false;

  std::vector<std::unique_ptr<Output>> outputs;
  std::vector<std::unique_ptr<Barrier>> barriers;
  std::map<wl_surface *, Barrier *> barrierBySurface;
  std::vector<std::tuple<int32_t, int32_t, int32_t, int32_t>> lastLayout;

  deskflow::EiKeyState *keyState = nullptr;

  // geometry / state
  bool enabled = false;
  bool captured = false;
  bool rebuildPending = false;
  std::uint32_t activeSides = 0;
  int32_t shapeX = 0;
  int32_t shapeY = 0;
  int32_t shapeW = 1;
  int32_t shapeH = 1;
  // top-left of the layout bounding box in compositor coordinates; the
  // Deskflow computer shape is always reported with its origin at 0,0
  int32_t layoutMinX = 0;
  int32_t layoutMinY = 0;
  bool shapeInitialized = false;
  int32_t cursorX = 0;
  int32_t cursorY = 0;
  std::uint32_t sequenceNumber = 0;

  // pointer / barrier state
  Barrier *hoverBarrier = nullptr;
  bool pointerOnBarrier = false;
  std::uint32_t lastEnterSerial = 0;
  double pointerSurfaceX = 0;
  double pointerSurfaceY = 0;
  std::bitset<NumButtonIDs> buttons;
  double bufferDX = 0;
  double bufferDY = 0;
  double preCaptureDX = 0;
  double preCaptureDY = 0;

  // scroll accumulation
  double frameValue120X = 0;
  double frameValue120Y = 0;
  double frameAxisX = 0;
  double frameAxisY = 0;
  double scrollAccumX = 0;
  double scrollAccumY = 0;

  // capture state
  Barrier *captureBarrier = nullptr;
  zwp_locked_pointer_v1 *lockedPointer = nullptr;
  zwp_relative_pointer_v1 *relativePointer = nullptr;
  zwp_keyboard_shortcuts_inhibitor_v1 *shortcutInhibitor = nullptr;
  bool destroyingLock = false;

  // keyboard state
  KeyID lastPressed = kKeyNone;
  KeyID repeatKey = kKeyNone;
  KeyButton repeatButton = 0;
  std::int32_t repeatRate = 25;
  std::int32_t repeatDelay = 600;
  EventQueueTimer *repeatTimer = nullptr;

  bool hotkeyWarningShown = false;

  Impl(WlrComputer *computer, IEventQueue *eventQueue);
  ~Impl();

  void initWayland();
  void destroyWayland();
  void ensureXdgOutput(Output *output);
  void addOutput(std::uint32_t globalName);
  void removeOutputByGlobal(std::uint32_t globalName);
  void removeOutput(Output *output);

  void ensureVirtualDevices();
  void destroyVirtualDevices();
  void sendVirtualKeymap();
  void sendVirtualModifiers();

  void setQueueBuffer(deskflow::WlrEventQueueBuffer *buffer);
  void finishInit();
  void ensureDataControlDevice();
  void destroyDataControl();
  void onDataOffer(ext_data_control_offer_v1 *offer);
  void onSelection(ext_data_control_offer_v1 *offer);
  void onPrimarySelection(ext_data_control_offer_v1 *offer);
  void onDataControlFinished();
  void onSourceSend(const char *mime, int32_t fd);
  void onSourceCancelled(ext_data_control_source_v1 *source);
  void updateClipboardPollFds();
  void cancelClipboardRead();
  void startClipboardRead();
  void startNextClipboardRead();
  void onClipboardReadReady();
  void writeClipboardJob(ClipboardWriteJob *job);
  void onClipboardWriteReady(ClipboardWriteJob *job);
  QByteArray encodeSelection(const std::string &mime) const;
  bool setLocalClipboard(const IClipboard *clipboard);
  bool getLocalClipboard(IClipboard *clipboard) const;
  void sendClipboardEvent(EventTypes type, ClipboardID id);

  void updateLayout();
  void rebuildBarriers();
  void destroyBarriers();
  bool isOuterEdge(const Output *output, Edge edge) const;
  Barrier *createBarrier(Output *output, Edge edge);
  void destroyBarrier(Barrier *barrier);
  void removeBarrier(Barrier *barrier);
  void setInputRegion(wl_surface *surface, const Strip *strip);
  bool attachBarrierBuffer(Barrier *barrier);

  void ensureRelativePointer();
  void flushSecondaryMotion();
  void beginCapture();
  void endCapture(int32_t targetX, int32_t targetY);
  void releasePointerLock();
  std::pair<double, double> releaseHint(const Barrier *barrier, int32_t targetX, int32_t targetY) const;
  void pointerPosition(const Barrier *barrier, double sx, double sy, int32_t &gx, int32_t &gy) const;

  void sendEvent(EventTypes type, void *data);
  void handleSystemEvent();

  // event handlers
  void onRegistryGlobal(std::uint32_t name, const char *interface, std::uint32_t version);
  void onRegistryGlobalRemove(std::uint32_t name);
  void onSeatCapabilities(std::uint32_t caps);
  void onPointerEnter(wl_surface *surface, double sx, double sy, std::uint32_t serial);
  void onPointerLeave(wl_surface *surface);
  void onPointerMotion(double sx, double sy);
  void onPointerButton(std::uint32_t button, std::uint32_t state);
  void onPointerAxis(std::uint32_t axis, double value);
  void onPointerAxisValue120(std::uint32_t axis, int32_t value120);
  void onPointerFrame();
  void onKeyboardKeymap(std::uint32_t format, std::int32_t fd, std::uint32_t size);
  void onKeyboardEnter(wl_array *keys);
  void onKeyboardLeave();
  void onKeyboardKey(std::uint32_t key, std::uint32_t state);
  void onKeyboardModifiers(std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked, std::uint32_t group);
  void onKeyboardRepeatInfo(std::int32_t rate, std::int32_t delay);
  void onRelativeMotion(double dx, double dy);
  void onLocked();
  void onUnlocked();
  void onLayerConfigure(Barrier *barrier, std::uint32_t serial, std::uint32_t width, std::uint32_t height);
  void onLayerClosed(Barrier *barrier);

  void pressKey(std::uint32_t keycode);
  void releaseKey(std::uint32_t keycode);
  void startRepeat(KeyID keyid, KeyButton button);
  void stopRepeat();
  void onRepeatTimer();

  void fakeKey(std::uint32_t keycode, bool isDown);
  void fakeMouseMove(int32_t x, int32_t y);
  void fakeMouseRelativeMove(int32_t dx, int32_t dy);
  void fakeMouseButton(ButtonID id, bool press);
  void fakeMouseWheel(ScrollDelta delta);
};

// ---------------------------------------------------------------------------
// Wayland protocol listeners
// ---------------------------------------------------------------------------

namespace {

using Impl = WlrComputer::Impl;
using Edge = WlrComputer::Impl::Edge;
using Output = WlrComputer::Impl::Output;
using Barrier = WlrComputer::Impl::Barrier;

const char *edgeName(Edge edge)
{
  switch (edge) {
  case Edge::Left:
    return "left";
  case Edge::Right:
    return "right";
  case Edge::Top:
    return "top";
  case Edge::Bottom:
    return "bottom";
  }
  return "unknown";
}

void registryGlobal(void *data, wl_registry *, std::uint32_t name, const char *interface, std::uint32_t version)
{
  static_cast<Impl *>(data)->onRegistryGlobal(name, interface, version);
}

void registryGlobalRemove(void *data, wl_registry *, std::uint32_t name)
{
  static_cast<Impl *>(data)->onRegistryGlobalRemove(name);
}

const wl_registry_listener registryListener = {registryGlobal, registryGlobalRemove};

void seatCapabilities(void *data, wl_seat *, std::uint32_t caps)
{
  static_cast<Impl *>(data)->onSeatCapabilities(caps);
}

void seatName(void *, wl_seat *, const char *)
{
}

const wl_seat_listener seatListener = {seatCapabilities, seatName};

void shmFormat(void *, wl_shm *, std::uint32_t)
{
}

const wl_shm_listener shmListener = {shmFormat};

void outputGeometry(
    void *, wl_output *, int32_t, int32_t, int32_t, int32_t, int32_t, const char *, const char *, int32_t
)
{
}

void outputMode(void *, wl_output *, std::uint32_t, int32_t, int32_t, int32_t)
{
}

void outputDone(void *, wl_output *)
{
}

void outputScale(void *, wl_output *, int32_t)
{
}

const wl_output_listener outputListener = {outputGeometry, outputMode, outputDone, outputScale};

void xdgOutputLogicalPosition(void *data, zxdg_output_v1 *, int32_t x, int32_t y)
{
  auto *output = static_cast<Output *>(data);
  output->x = x;
  output->y = y;
}

void xdgOutputLogicalSize(void *data, zxdg_output_v1 *, int32_t width, int32_t height)
{
  auto *output = static_cast<Output *>(data);
  output->w = width;
  output->h = height;
}

void xdgOutputDone(void *data, zxdg_output_v1 *)
{
  auto *output = static_cast<Output *>(data);
  output->hasLogical = output->w > 0 && output->h > 0;
  output->impl->updateLayout();
}

void xdgOutputName(void *data, zxdg_output_v1 *, const char *name)
{
  static_cast<Output *>(data)->name = name ? name : "";
}

void xdgOutputDescription(void *, zxdg_output_v1 *, const char *)
{
}

const zxdg_output_v1_listener xdgOutputListener = {
    xdgOutputLogicalPosition, xdgOutputLogicalSize, xdgOutputDone, xdgOutputName, xdgOutputDescription
};

void surfaceEnter(void *, wl_surface *, wl_output *)
{
}

void surfaceLeave(void *, wl_surface *, wl_output *)
{
}

void surfacePreferredBufferScale(void *, wl_surface *, int32_t)
{
}

void surfacePreferredBufferTransform(void *, wl_surface *, std::uint32_t)
{
}

const wl_surface_listener surfaceListener = {
    surfaceEnter, surfaceLeave, surfacePreferredBufferScale, surfacePreferredBufferTransform
};

void bufferRelease(void *, wl_buffer *)
{
}

const wl_buffer_listener bufferListener = {bufferRelease};

void layerSurfaceConfigure(
    void *data, zwlr_layer_surface_v1 *layerSurface, std::uint32_t serial, std::uint32_t width, std::uint32_t height
)
{
  static_cast<Barrier *>(data)->impl->onLayerConfigure(static_cast<Barrier *>(data), serial, width, height);
  (void)layerSurface;
}

void layerSurfaceClosed(void *data, zwlr_layer_surface_v1 *)
{
  static_cast<Barrier *>(data)->impl->onLayerClosed(static_cast<Barrier *>(data));
}

const zwlr_layer_surface_v1_listener layerSurfaceListener = {layerSurfaceConfigure, layerSurfaceClosed};

void pointerEnter(void *data, wl_pointer *, std::uint32_t serial, wl_surface *surface, wl_fixed_t sx, wl_fixed_t sy)
{
  static_cast<Impl *>(data)->onPointerEnter(surface, wl_fixed_to_double(sx), wl_fixed_to_double(sy), serial);
}

void pointerLeave(void *data, wl_pointer *, std::uint32_t, wl_surface *surface)
{
  static_cast<Impl *>(data)->onPointerLeave(surface);
}

void pointerMotion(void *data, wl_pointer *, std::uint32_t, wl_fixed_t sx, wl_fixed_t sy)
{
  static_cast<Impl *>(data)->onPointerMotion(wl_fixed_to_double(sx), wl_fixed_to_double(sy));
}

void pointerButton(void *data, wl_pointer *, std::uint32_t, std::uint32_t, std::uint32_t button, std::uint32_t state)
{
  static_cast<Impl *>(data)->onPointerButton(button, state);
}

void pointerAxis(void *data, wl_pointer *, std::uint32_t, std::uint32_t axis, wl_fixed_t value)
{
  static_cast<Impl *>(data)->onPointerAxis(axis, wl_fixed_to_double(value));
}

void pointerFrame(void *data, wl_pointer *)
{
  static_cast<Impl *>(data)->onPointerFrame();
}

void pointerAxisSource(void *, wl_pointer *, std::uint32_t)
{
}

void pointerAxisStop(void *, wl_pointer *, std::uint32_t, std::uint32_t)
{
}

void pointerAxisDiscrete(void *, wl_pointer *, std::uint32_t, int32_t)
{
}

void pointerAxisValue120(void *data, wl_pointer *, std::uint32_t axis, int32_t value120)
{
  static_cast<Impl *>(data)->onPointerAxisValue120(axis, value120);
}

const wl_pointer_listener pointerListener = {
    pointerEnter,      pointerLeave,    pointerMotion,       pointerButton,       pointerAxis, pointerFrame,
    pointerAxisSource, pointerAxisStop, pointerAxisDiscrete, pointerAxisValue120, nullptr,
};

void keyboardKeymap(void *data, wl_keyboard *, std::uint32_t format, std::int32_t fd, std::uint32_t size)
{
  static_cast<Impl *>(data)->onKeyboardKeymap(format, fd, size);
}

void keyboardEnter(void *data, wl_keyboard *, std::uint32_t, wl_surface *, wl_array *keys)
{
  static_cast<Impl *>(data)->onKeyboardEnter(keys);
}

void keyboardLeave(void *data, wl_keyboard *, std::uint32_t, wl_surface *)
{
  static_cast<Impl *>(data)->onKeyboardLeave();
}

void keyboardKey(void *data, wl_keyboard *, std::uint32_t, std::uint32_t, std::uint32_t key, std::uint32_t state)
{
  static_cast<Impl *>(data)->onKeyboardKey(key, state);
}

void keyboardModifiers(
    void *data, wl_keyboard *, std::uint32_t, std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked,
    std::uint32_t group
)
{
  static_cast<Impl *>(data)->onKeyboardModifiers(depressed, latched, locked, group);
}

void keyboardRepeatInfo(void *data, wl_keyboard *, std::int32_t rate, std::int32_t delay)
{
  static_cast<Impl *>(data)->onKeyboardRepeatInfo(rate, delay);
}

const wl_keyboard_listener keyboardListener = {keyboardKeymap, keyboardEnter,     keyboardLeave,
                                               keyboardKey,    keyboardModifiers, keyboardRepeatInfo};

void relativeMotion(
    void *data, zwp_relative_pointer_v1 *, std::uint32_t, std::uint32_t, wl_fixed_t dx, wl_fixed_t dy, wl_fixed_t,
    wl_fixed_t
)
{
  static_cast<Impl *>(data)->onRelativeMotion(wl_fixed_to_double(dx), wl_fixed_to_double(dy));
}

const zwp_relative_pointer_v1_listener relativePointerListener = {relativeMotion};

void lockedPointerLocked(void *data, zwp_locked_pointer_v1 *)
{
  static_cast<Impl *>(data)->onLocked();
}

void lockedPointerUnlocked(void *data, zwp_locked_pointer_v1 *)
{
  static_cast<Impl *>(data)->onUnlocked();
}

const zwp_locked_pointer_v1_listener lockedPointerListener = {lockedPointerLocked, lockedPointerUnlocked};

void shortcutInhibitorActive(void *, zwp_keyboard_shortcuts_inhibitor_v1 *)
{
}

void shortcutInhibitorInactive(void *, zwp_keyboard_shortcuts_inhibitor_v1 *)
{
}

const zwp_keyboard_shortcuts_inhibitor_v1_listener shortcutInhibitorListener = {
    shortcutInhibitorActive, shortcutInhibitorInactive
};

using DataOffer = WlrComputer::Impl::DataOffer;

void dataControlOfferMime(void *data, ext_data_control_offer_v1 *, const char *mime)
{
  static_cast<DataOffer *>(data)->mimes.emplace_back(mime ? mime : "");
}

const ext_data_control_offer_v1_listener dataControlOfferListener = {dataControlOfferMime};

void dataControlDataOffer(void *data, ext_data_control_device_v1 *, ext_data_control_offer_v1 *offer)
{
  static_cast<Impl *>(data)->onDataOffer(offer);
}

void dataControlSelection(void *data, ext_data_control_device_v1 *, ext_data_control_offer_v1 *offer)
{
  static_cast<Impl *>(data)->onSelection(offer);
}

void dataControlFinished(void *data, ext_data_control_device_v1 *)
{
  static_cast<Impl *>(data)->onDataControlFinished();
}

void dataControlPrimarySelection(void *data, ext_data_control_device_v1 *, ext_data_control_offer_v1 *offer)
{
  static_cast<Impl *>(data)->onPrimarySelection(offer);
}

const ext_data_control_device_v1_listener dataControlDeviceListener = {
    dataControlDataOffer, dataControlSelection, dataControlFinished, dataControlPrimarySelection
};

void dataControlSourceSend(void *data, ext_data_control_source_v1 *, const char *mime, int32_t fd)
{
  static_cast<Impl *>(data)->onSourceSend(mime, fd);
}

void dataControlSourceCancelled(void *data, ext_data_control_source_v1 *source)
{
  static_cast<Impl *>(data)->onSourceCancelled(source);
}

const ext_data_control_source_v1_listener dataControlSourceListener = {
    dataControlSourceSend, dataControlSourceCancelled
};

} // namespace

// ---------------------------------------------------------------------------
// Impl: construction, Wayland plumbing
// ---------------------------------------------------------------------------

WlrComputer::Impl::Impl(WlrComputer *computer, IEventQueue *eventQueue) : q(computer), events(eventQueue)
{
  clipboardCache = std::make_unique<deskflow::EiClipboard>(kClipboardClipboard);
  keyState = new deskflow::EiKeyState([this](std::uint32_t keycode, bool isDown) { fakeKey(keycode, isDown); }, events);
  try {
    initWayland();
  } catch (...) {
    delete keyState;
    keyState = nullptr;
    throw;
  }
}

WlrComputer::Impl::~Impl()
{
  if (captured) {
    endCapture(cursorX, cursorY);
  }
  destroyBarriers();
  destroyVirtualDevices();
  destroyWayland();
  delete keyState;
  keyState = nullptr;
}

void WlrComputer::Impl::initWayland()
{
  display = wl_display_connect(nullptr);
  if (!display) {
    throw std::runtime_error("wayland wlr backend: cannot connect to the Wayland display");
  }

  registry = wl_display_get_registry(display);
  wl_registry_add_listener(registry, &registryListener, this);

  // globals are announced, listeners installed, objects bound
  if (wl_display_roundtrip(display) < 0) {
    throw std::runtime_error("wayland wlr backend: failed to roundtrip the registry");
  }

  // bind requests have been flushed; create xdg-output objects for the outputs
  // that were announced before the manager was bound
  for (auto &output : outputs) {
    ensureXdgOutput(output.get());
  }

  // seat capabilities, output logical geometry, initial keymap/repeat info
  wl_display_roundtrip(display);
  wl_display_roundtrip(display);

  std::vector<std::string> missing;
  if (!compositor) {
    missing.emplace_back("wl_compositor");
  }
  if (!shm) {
    missing.emplace_back("wl_shm");
  }
  if (!seat || !pointer) {
    missing.emplace_back("wl_seat(wl_pointer)");
  }
  if (!seat || !keyboard) {
    missing.emplace_back("wl_seat(wl_keyboard)");
  }
  if (!xdgOutputManager) {
    missing.emplace_back("zxdg_output_manager_v1");
  }
  if (!layerShell) {
    missing.emplace_back("zwlr_layer_shell_v1");
  }
  if (!virtualPointerManager) {
    missing.emplace_back("zwlr_virtual_pointer_manager_v1");
  }
  if (!virtualKeyboardManager) {
    missing.emplace_back("zwp_virtual_keyboard_manager_v1");
  }
  if (!pointerConstraints) {
    missing.emplace_back("zwp_pointer_constraints_v1");
  }
  if (!relativePointerManager) {
    missing.emplace_back("zwp_relative_pointer_manager_v1");
  }
  if (shortcutInhibitManager == nullptr) {
    LOG_WARN(
        "wayland wlr backend: zwp_keyboard_shortcuts_inhibit_manager_v1 not available; "
        "compositor key bindings may not be forwarded while capturing"
    );
  }
  if (!missing.empty()) {
    std::string list;
    for (const auto &m : missing) {
      list += (list.empty() ? "" : ", ") + m;
    }
    destroyWayland();
    throw std::runtime_error("wayland wlr backend: compositor is missing required protocols: " + list);
  }

  ensureRelativePointer();
  updateLayout();
  ensureVirtualDevices();

  LOG_INFO("wayland wlr backend: connected, %zu output(s)", outputs.size());
}

void WlrComputer::Impl::destroyWayland()
{
  destroyDataControl();
  if (dataControlManager) {
    ext_data_control_manager_v1_destroy(dataControlManager);
    dataControlManager = nullptr;
  }
  if (virtualKeyboard) {
    zwp_virtual_keyboard_v1_destroy(virtualKeyboard);
    virtualKeyboard = nullptr;
  }
  if (virtualPointer) {
    zwlr_virtual_pointer_v1_destroy(virtualPointer);
    virtualPointer = nullptr;
  }
  if (shortcutInhibitor) {
    zwp_keyboard_shortcuts_inhibitor_v1_destroy(shortcutInhibitor);
    shortcutInhibitor = nullptr;
  }
  if (lockedPointer) {
    zwp_locked_pointer_v1_destroy(lockedPointer);
    lockedPointer = nullptr;
  }
  for (auto &output : outputs) {
    if (output->xdgOutput) {
      zxdg_output_v1_destroy(output->xdgOutput);
      output->xdgOutput = nullptr;
    }
    if (output->wlOutput) {
      wl_output_destroy(output->wlOutput);
      output->wlOutput = nullptr;
    }
  }
  outputs.clear();
  if (keyboard) {
    wl_keyboard_destroy(keyboard);
    keyboard = nullptr;
  }
  if (pointer) {
    wl_pointer_destroy(pointer);
    pointer = nullptr;
  }
  if (seat) {
    wl_seat_destroy(seat);
    seat = nullptr;
  }
  if (shortcutInhibitManager) {
    zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(shortcutInhibitManager);
    shortcutInhibitManager = nullptr;
  }
  if (relativePointerManager) {
    zwp_relative_pointer_manager_v1_destroy(relativePointerManager);
    relativePointerManager = nullptr;
  }
  if (pointerConstraints) {
    zwp_pointer_constraints_v1_destroy(pointerConstraints);
    pointerConstraints = nullptr;
  }
  if (virtualKeyboardManager) {
    zwp_virtual_keyboard_manager_v1_destroy(virtualKeyboardManager);
    virtualKeyboardManager = nullptr;
  }
  if (virtualPointerManager) {
    zwlr_virtual_pointer_manager_v1_destroy(virtualPointerManager);
    virtualPointerManager = nullptr;
  }
  if (layerShell) {
    zwlr_layer_shell_v1_destroy(layerShell);
    layerShell = nullptr;
  }
  if (xdgOutputManager) {
    zxdg_output_manager_v1_destroy(xdgOutputManager);
    xdgOutputManager = nullptr;
  }
  if (shm) {
    wl_shm_destroy(shm);
    shm = nullptr;
  }
  if (compositor) {
    wl_compositor_destroy(compositor);
    compositor = nullptr;
  }
  if (registry) {
    wl_registry_destroy(registry);
    registry = nullptr;
  }
  if (display) {
    wl_display_disconnect(display);
    display = nullptr;
  }
}

void WlrComputer::Impl::onRegistryGlobal(std::uint32_t name, const char *interface, std::uint32_t version)
{
  const std::string iface{interface};

  auto bind = [&](const wl_interface *wlInterface, std::uint32_t maxVersion) {
    return wl_registry_bind(registry, name, wlInterface, std::min(version, maxVersion));
  };

  if (iface == wl_compositor_interface.name) {
    compositor = static_cast<wl_compositor *>(bind(&wl_compositor_interface, 4));
  } else if (iface == wl_shm_interface.name) {
    shm = static_cast<wl_shm *>(bind(&wl_shm_interface, 1));
    wl_shm_add_listener(shm, &shmListener, this);
  } else if (iface == wl_seat_interface.name) {
    if (seat) {
      return;
    }
    seat = static_cast<wl_seat *>(bind(&wl_seat_interface, 8));
    wl_seat_add_listener(seat, &seatListener, this);
  } else if (iface == wl_output_interface.name) {
    addOutput(name);
  } else if (iface == zxdg_output_manager_v1_interface.name) {
    if (xdgOutputManager) {
      return;
    }
    xdgOutputManager = static_cast<zxdg_output_manager_v1 *>(bind(&zxdg_output_manager_v1_interface, 2));
    for (auto &output : outputs) {
      ensureXdgOutput(output.get());
    }
  } else if (iface == ext_data_control_manager_v1_interface.name) {
    if (dataControlManager) {
      return;
    }
    dataControlManager = static_cast<ext_data_control_manager_v1 *>(bind(&ext_data_control_manager_v1_interface, 1));
    if (initialized) {
      ensureDataControlDevice();
    }
  } else if (iface == zwlr_layer_shell_v1_interface.name) {
    layerShell = static_cast<zwlr_layer_shell_v1 *>(bind(&zwlr_layer_shell_v1_interface, 4));
  } else if (iface == zwlr_virtual_pointer_manager_v1_interface.name) {
    virtualPointerManager =
        static_cast<zwlr_virtual_pointer_manager_v1 *>(bind(&zwlr_virtual_pointer_manager_v1_interface, 2));
  } else if (iface == zwp_virtual_keyboard_manager_v1_interface.name) {
    virtualKeyboardManager =
        static_cast<zwp_virtual_keyboard_manager_v1 *>(bind(&zwp_virtual_keyboard_manager_v1_interface, 1));
  } else if (iface == zwp_pointer_constraints_v1_interface.name) {
    pointerConstraints = static_cast<zwp_pointer_constraints_v1 *>(bind(&zwp_pointer_constraints_v1_interface, 1));
  } else if (iface == zwp_relative_pointer_manager_v1_interface.name) {
    relativePointerManager =
        static_cast<zwp_relative_pointer_manager_v1 *>(bind(&zwp_relative_pointer_manager_v1_interface, 1));
    ensureRelativePointer();
  } else if (iface == zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name) {
    shortcutInhibitManager = static_cast<zwp_keyboard_shortcuts_inhibit_manager_v1 *>(
        bind(&zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1)
    );
  }
}

void WlrComputer::Impl::onRegistryGlobalRemove(std::uint32_t name)
{
  removeOutputByGlobal(name);
}

void WlrComputer::Impl::addOutput(std::uint32_t globalName)
{
  auto output = std::make_unique<Output>();
  output->impl = this;
  output->globalName = globalName;
  output->wlOutput = static_cast<wl_output *>(wl_registry_bind(registry, globalName, &wl_output_interface, 3));
  wl_output_add_listener(output->wlOutput, &outputListener, output.get());
  auto *raw = output.get();
  outputs.push_back(std::move(output));
  ensureXdgOutput(raw);
}

void WlrComputer::Impl::ensureXdgOutput(Output *output)
{
  if (!xdgOutputManager || output->xdgOutput) {
    return;
  }
  output->xdgOutput = zxdg_output_manager_v1_get_xdg_output(xdgOutputManager, output->wlOutput);
  zxdg_output_v1_add_listener(output->xdgOutput, &xdgOutputListener, output);
}

void WlrComputer::Impl::removeOutputByGlobal(std::uint32_t globalName)
{
  for (auto it = outputs.begin(); it != outputs.end(); ++it) {
    if ((*it)->globalName == globalName) {
      removeOutput(it->get());
      return;
    }
  }
}

void WlrComputer::Impl::removeOutput(Output *output)
{
  // take down barriers sitting on this output first
  std::vector<Barrier *> orphaned;
  for (auto &barrier : barriers) {
    if (barrier->output == output) {
      orphaned.push_back(barrier.get());
    }
  }
  for (auto *barrier : orphaned) {
    removeBarrier(barrier);
  }

  if (output->xdgOutput) {
    zxdg_output_v1_destroy(output->xdgOutput);
    output->xdgOutput = nullptr;
  }
  if (output->wlOutput) {
    wl_output_destroy(output->wlOutput);
    output->wlOutput = nullptr;
  }
  outputs.erase(
      std::remove_if(outputs.begin(), outputs.end(), [output](const auto &o) { return o.get() == output; }),
      outputs.end()
  );
  updateLayout();
}

void WlrComputer::Impl::onSeatCapabilities(std::uint32_t caps)
{
  const bool hasPointer = (caps & WL_SEAT_CAPABILITY_POINTER) != 0;
  const bool hasKeyboard = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0;

  if (hasPointer && !pointer) {
    pointer = wl_seat_get_pointer(seat);
    wl_pointer_add_listener(pointer, &pointerListener, this);
    ensureRelativePointer();
  } else if (!hasPointer && pointer) {
    if (captured) {
      LOG_WARN("wayland wlr backend: pointer capability lost while capturing input");
    }
    if (wl_pointer_get_version(pointer) >= WL_POINTER_RELEASE_SINCE_VERSION) {
      wl_pointer_release(pointer);
    } else {
      wl_pointer_destroy(pointer);
    }
    pointer = nullptr;
  }

  if (hasKeyboard && !keyboard) {
    keyboard = wl_seat_get_keyboard(seat);
    wl_keyboard_add_listener(keyboard, &keyboardListener, this);
  } else if (!hasKeyboard && keyboard) {
    if (wl_keyboard_get_version(keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION) {
      wl_keyboard_release(keyboard);
    } else {
      wl_keyboard_destroy(keyboard);
    }
    keyboard = nullptr;
  }

  if (initialized) {
    ensureDataControlDevice();
  }
}

// ---------------------------------------------------------------------------
// virtual input devices
// ---------------------------------------------------------------------------

void WlrComputer::Impl::ensureVirtualDevices()
{
  if (!virtualPointer && virtualPointerManager && seat) {
    virtualPointer = zwlr_virtual_pointer_manager_v1_create_virtual_pointer(virtualPointerManager, seat);
  }
  if (!virtualKeyboard && virtualKeyboardManager && seat) {
    virtualKeyboard = zwp_virtual_keyboard_manager_v1_create_virtual_keyboard(virtualKeyboardManager, seat);
    sendVirtualKeymap();
  }
}

void WlrComputer::Impl::destroyVirtualDevices()
{
  if (virtualKeyboard) {
    zwp_virtual_keyboard_v1_destroy(virtualKeyboard);
    virtualKeyboard = nullptr;
    virtualKeymapSent = false;
  }
  if (virtualPointer) {
    zwlr_virtual_pointer_v1_destroy(virtualPointer);
    virtualPointer = nullptr;
  }
  if (display) {
    wl_display_flush(display);
  }
}

void WlrComputer::Impl::sendVirtualKeymap()
{
  if (!virtualKeyboard) {
    return;
  }
  const std::string keymap = keyState->getKeymapString();
  if (keymap.empty()) {
    LOG_WARN("wayland wlr backend: no keymap available for the virtual keyboard");
    return;
  }
  int fd = createShmFile(keymap.size());
  if (fd < 0) {
    LOG_ERR("wayland wlr backend: failed to create keymap file: %s", strerror(errno));
    return;
  }
  const char *ptr = keymap.data();
  size_t left = keymap.size();
  while (left > 0) {
    ssize_t written = write(fd, ptr, left);
    if (written <= 0) {
      LOG_ERR("wayland wlr backend: failed to write keymap: %s", strerror(errno));
      close(fd);
      return;
    }
    ptr += written;
    left -= static_cast<size_t>(written);
  }
  lseek(fd, 0, SEEK_SET);
  zwp_virtual_keyboard_v1_keymap(
      virtualKeyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, static_cast<std::uint32_t>(keymap.size())
  );
  close(fd);
  virtualKeymapSent = true;
}

void WlrComputer::Impl::sendVirtualModifiers()
{
  if (!virtualKeyboard) {
    return;
  }
  std::uint32_t depressed = 0;
  std::uint32_t latched = 0;
  std::uint32_t locked = 0;
  std::uint32_t group = 0;
  keyState->getModifiers(depressed, latched, locked, group);
  zwp_virtual_keyboard_v1_modifiers(virtualKeyboard, depressed, latched, locked, group);
}

// ---------------------------------------------------------------------------
// clipboard (ext-data-control-v1)
// ---------------------------------------------------------------------------

void WlrComputer::Impl::setQueueBuffer(deskflow::WlrEventQueueBuffer *buffer)
{
  queueBuffer = buffer;
}

void WlrComputer::Impl::updateClipboardPollFds()
{
  if (!queueBuffer) {
    return;
  }
  std::vector<deskflow::WlrEventQueueBuffer::PollFd> fds;
  if (clipRead.fd >= 0) {
    fds.push_back({clipRead.fd, POLLIN, [this](short) { onClipboardReadReady(); }});
  }
  for (auto &job : clipWrites) {
    if (job->fd >= 0) {
      ClipboardWriteJob *raw = job.get();
      fds.push_back({job->fd, POLLOUT, [this, raw](short) { onClipboardWriteReady(raw); }});
    }
  }
  queueBuffer->setExtraFds(std::move(fds));
}

void WlrComputer::Impl::cancelClipboardRead()
{
  if (clipRead.fd >= 0) {
    close(clipRead.fd);
    clipRead.fd = -1;
  }
  clipRead.pending.clear();
  clipRead.results.clear();
  clipRead.current.clear();
  updateClipboardPollFds();
}

void WlrComputer::Impl::startClipboardRead()
{
  cancelClipboardRead();
  if (ownSelection || !selectionOffer || !clipboardCache) {
    return;
  }
  const auto &available = selectionOffer->mimes;
  if (available.empty()) {
    return;
  }
  struct MimeFormat
  {
    const char *mime;
    IClipboard::Format format;
  };
  // Richer formats first; later entries only fill formats not read yet.
  static constexpr MimeFormat kMimes[] = {
#ifdef HAVE_LIBPORTAL_CLIPBOARD
      {"image/png", IClipboard::Format::Bitmap},
#endif
      {"text/html", IClipboard::Format::HTML},   {"text/plain;charset=utf-8", IClipboard::Format::Text},
      {"text/plain", IClipboard::Format::Text},  {"UTF8_STRING", IClipboard::Format::Text},
  };
  for (const auto &entry : kMimes) {
    const bool queued = std::any_of(clipRead.pending.begin(), clipRead.pending.end(), [&](const auto &request) {
      return request.format == entry.format;
    });
    if (queued || std::find(available.begin(), available.end(), entry.mime) == available.end()) {
      continue;
    }
    clipRead.pending.push_back({entry.mime, entry.format});
  }
  if (clipRead.pending.empty()) {
    return;
  }
  const size_t maxBytes = maximumClipboardSize > (std::numeric_limits<size_t>::max() / 1024)
                              ? std::numeric_limits<size_t>::max()
                              : maximumClipboardSize * 1024;
  clipRead.limit = std::min<size_t>(maxBytes, static_cast<size_t>(std::numeric_limits<int>::max()));
  startNextClipboardRead();
}

void WlrComputer::Impl::startNextClipboardRead()
{
  if (clipRead.pending.empty()) {
    updateClipboardPollFds();
    if (clipRead.results.empty()) {
      LOG_DEBUG("clipboard: data-control selection produced no supported data");
      return;
    }
    clipboardCache->open(0);
    clipboardCache->empty();
    for (const auto &[format, data] : clipRead.results) {
      clipboardCache->add(format, data);
    }
    clipboardCache->close();
    LOG_DEBUG("clipboard: read local selection, %zu format(s)", clipRead.results.size());
    clipRead.results.clear();
    sendClipboardEvent(EventTypes::ClipboardGrabbed, kClipboardClipboard);
    return;
  }
  if (!selectionOffer || !selectionOffer->proxy) {
    cancelClipboardRead();
    return;
  }
  const auto request = clipRead.pending.front();
  clipRead.pending.erase(clipRead.pending.begin());
  int fds[2];
  if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
    LOG_WARN("clipboard: failed to create pipe: %s", strerror(errno));
    cancelClipboardRead();
    return;
  }
  ext_data_control_offer_v1_receive(selectionOffer->proxy, request.mime.c_str(), fds[1]);
  wl_display_flush(display);
  close(fds[1]);
  clipRead.fd = fds[0];
  clipRead.current.clear();
  clipRead.currentMime = request.mime;
  clipRead.currentFormat = request.format;
  updateClipboardPollFds();
}

void WlrComputer::Impl::onClipboardReadReady()
{
  if (clipRead.fd < 0) {
    return;
  }
  char buf[65536];
  bool done = false;
  for (;;) {
    const size_t size = static_cast<size_t>(clipRead.current.size());
    if (size >= clipRead.limit) {
      done = true;
      break;
    }
    const auto want = std::min<size_t>(sizeof(buf), clipRead.limit - size);
    const ssize_t n = read(clipRead.fd, buf, want);
    if (n > 0) {
      clipRead.current.append(buf, static_cast<qsizetype>(n));
      continue;
    }
    if (n == 0) {
      done = true;
      break;
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      break;
    }
    done = true;
    break;
  }
  if (!done) {
    return;
  }

  close(clipRead.fd);
  clipRead.fd = -1;
  QByteArray bytes = clipRead.current;
  clipRead.current.clear();
  if (!bytes.isEmpty()) {
    if (clipRead.currentFormat != IClipboard::Format::Bitmap) {
      while (bytes.endsWith('\0')) {
        bytes.chop(1);
      }
      bytes.replace("\r\n", "\n");
    }
    QByteArray data;
#ifdef HAVE_LIBPORTAL_CLIPBOARD
    data = deskflow::PortalClipboard::decodeFormat(clipRead.currentFormat, bytes);
#else
    data = clipRead.currentFormat == IClipboard::Format::Bitmap ? QByteArray() : bytes;
#endif
    if (!data.isEmpty()) {
      clipRead.results.emplace_back(
          clipRead.currentFormat, std::string(data.constData(), static_cast<size_t>(data.size()))
      );
    }
  }
  startNextClipboardRead();
}

void WlrComputer::Impl::writeClipboardJob(ClipboardWriteJob *job)
{
  while (job->written < job->bytes.size()) {
    const ssize_t n =
        write(job->fd, job->bytes.constData() + job->written, static_cast<size_t>(job->bytes.size() - job->written));
    if (n > 0) {
      job->written += n;
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      return;
    }
    LOG_WARN("clipboard: write failed: %s", strerror(errno));
    break;
  }
  if (job->fd >= 0) {
    close(job->fd);
    job->fd = -1;
  }
  LOG_DEBUG("clipboard: served %s (%lld bytes)", job->mime.c_str(), static_cast<long long>(job->written));
  clipWrites.erase(
      std::remove_if(clipWrites.begin(), clipWrites.end(), [job](const auto &entry) { return entry.get() == job; }),
      clipWrites.end()
  );
}

void WlrComputer::Impl::onClipboardWriteReady(ClipboardWriteJob *job)
{
  writeClipboardJob(job);
  updateClipboardPollFds();
}

void WlrComputer::Impl::finishInit()
{
  initialized = true;
  if (!dataControlManager) {
    LOG_WARN("wayland wlr backend: compositor has no ext_data_control_manager_v1, clipboard sharing disabled");
    return;
  }
  ensureDataControlDevice();
  if (!dataControlDevice) {
    LOG_WARN("wayland wlr backend: failed to create the data-control device, clipboard sharing disabled");
    return;
  }
  // Receive the initial offers/selection the compositor sends on device creation.
  wl_display_roundtrip(display);
  LOG_INFO("wayland wlr backend: clipboard sharing via ext-data-control-v1");
}

void WlrComputer::Impl::ensureDataControlDevice()
{
  if (dataControlDevice || !dataControlManager || !seat) {
    return;
  }
  dataControlDevice = ext_data_control_manager_v1_get_data_device(dataControlManager, seat);
  ext_data_control_device_v1_add_listener(dataControlDevice, &dataControlDeviceListener, this);
  wl_display_flush(display);
}

void WlrComputer::Impl::destroyDataControl()
{
  cancelClipboardRead();
  for (auto &job : clipWrites) {
    if (job->fd >= 0) {
      close(job->fd);
      job->fd = -1;
    }
  }
  clipWrites.clear();
  updateClipboardPollFds();
  if (dataSource) {
    ext_data_control_source_v1_destroy(dataSource);
    dataSource = nullptr;
  }
  ownSelection = false;
  if (selectionOffer) {
    ext_data_control_offer_v1_destroy(selectionOffer->proxy);
    selectionOffer.reset();
  }
  for (auto &offer : pendingOffers) {
    if (offer->proxy) {
      ext_data_control_offer_v1_destroy(offer->proxy);
    }
  }
  pendingOffers.clear();
  if (dataControlDevice) {
    ext_data_control_device_v1_destroy(dataControlDevice);
    dataControlDevice = nullptr;
  }
}

void WlrComputer::Impl::onDataOffer(ext_data_control_offer_v1 *offer)
{
  if (!offer) {
    return;
  }
  auto entry = std::make_unique<DataOffer>();
  entry->proxy = offer;
  ext_data_control_offer_v1_add_listener(offer, &dataControlOfferListener, entry.get());
  pendingOffers.push_back(std::move(entry));
}

void WlrComputer::Impl::onSelection(ext_data_control_offer_v1 *offer)
{
  cancelClipboardRead();
  if (selectionOffer) {
    ext_data_control_offer_v1_destroy(selectionOffer->proxy);
    selectionOffer.reset();
  }
  if (offer) {
    auto it = std::find_if(pendingOffers.begin(), pendingOffers.end(), [offer](const auto &entry) {
      return entry->proxy == offer;
    });
    if (it != pendingOffers.end()) {
      selectionOffer = std::move(*it);
      pendingOffers.erase(it);
    }
  }
  // While our own source is the selection, a selection event is either our own
  // offer or a foreign one announced before the source got cancelled; in the
  // latter case onSourceCancelled() processes it.
  if (initialized && !ownSelection) {
    startClipboardRead();
  }
}

void WlrComputer::Impl::onPrimarySelection(ext_data_control_offer_v1 *offer)
{
  if (!offer) {
    return;
  }
  auto it = std::find_if(pendingOffers.begin(), pendingOffers.end(), [offer](const auto &entry) {
    return entry->proxy == offer;
  });
  if (it != pendingOffers.end()) {
    ext_data_control_offer_v1_destroy((*it)->proxy);
    pendingOffers.erase(it);
  }
}

void WlrComputer::Impl::onDataControlFinished()
{
  LOG_WARN("wayland wlr backend: data-control device finished, clipboard sharing stopped");
  cancelClipboardRead();
  for (auto &job : clipWrites) {
    if (job->fd >= 0) {
      close(job->fd);
      job->fd = -1;
    }
  }
  clipWrites.clear();
  if (dataControlDevice) {
    ext_data_control_device_v1_destroy(dataControlDevice);
    dataControlDevice = nullptr;
  }
  if (dataSource) {
    ext_data_control_source_v1_destroy(dataSource);
    dataSource = nullptr;
  }
  ownSelection = false;
}

QByteArray WlrComputer::Impl::encodeSelection(const std::string &mime) const
{
  if (!clipboardCache) {
    return {};
  }
  auto format = IClipboard::Format::Text;
  if (mime == "image/png") {
    format = IClipboard::Format::Bitmap;
  } else if (mime.rfind("text/html", 0) == 0) {
    format = IClipboard::Format::HTML;
  }

  clipboardCache->open(0);
  QByteArray raw;
  if (clipboardCache->has(format)) {
    raw = QByteArray::fromStdString(clipboardCache->get(format));
  }
  clipboardCache->close();
  if (raw.isEmpty()) {
    return {};
  }
#ifdef HAVE_LIBPORTAL_CLIPBOARD
  return deskflow::PortalClipboard::encodeFormat(format, raw);
#else
  return format == IClipboard::Format::Bitmap ? QByteArray() : raw;
#endif
}

void WlrComputer::Impl::onSourceSend(const char *mime, int32_t fd)
{
  const QByteArray bytes = encodeSelection(mime ? mime : "");
  if (bytes.isEmpty()) {
    close(fd);
    LOG_DEBUG("clipboard: served %s (0 bytes)", mime ? mime : "?");
    return;
  }
  const int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
  auto job = std::make_unique<ClipboardWriteJob>();
  job->fd = fd;
  job->mime = mime ? mime : "";
  job->bytes = bytes;
  job->written = 0;
  ClipboardWriteJob *raw = job.get();
  clipWrites.push_back(std::move(job));
  writeClipboardJob(raw);
  updateClipboardPollFds();
}

void WlrComputer::Impl::onSourceCancelled(ext_data_control_source_v1 *source)
{
  ext_data_control_source_v1_destroy(source);
  if (dataSource == source) {
    dataSource = nullptr;
    ownSelection = false;
    // A foreign selection may already have been announced while our source
    // was still current; process it now.
    if (initialized) {
      startClipboardRead();
    }
  }
}

bool WlrComputer::Impl::setLocalClipboard(const IClipboard *clipboard)
{
  if (!clipboard || !clipboardCache || !dataControlManager || !dataControlDevice) {
    return false;
  }
  if (!IClipboard::copy(clipboardCache.get(), clipboard)) {
    return false;
  }

  clipboardCache->open(0);
#ifdef HAVE_LIBPORTAL_CLIPBOARD
  const bool hasBitmap = clipboardCache->has(IClipboard::Format::Bitmap);
#else
  const bool hasBitmap = false;
#endif
  const bool hasHtml = clipboardCache->has(IClipboard::Format::HTML);
  const bool hasText = clipboardCache->has(IClipboard::Format::Text);
  clipboardCache->close();

  std::vector<std::string> mimes;
  if (hasBitmap) {
    mimes.emplace_back("image/png");
  }
  if (hasHtml) {
    mimes.emplace_back("text/html");
  }
  if (hasText) {
    for (const char *mime : {"text/plain;charset=utf-8", "text/plain", "UTF8_STRING"}) {
      mimes.emplace_back(mime);
    }
  }
  if (mimes.empty()) {
    LOG_DEBUG("clipboard: nothing to offer, clipboard content is empty");
    return true;
  }

  if (dataSource) {
    ext_data_control_source_v1_destroy(dataSource);
    dataSource = nullptr;
  }
  dataSource = ext_data_control_manager_v1_create_data_source(dataControlManager);
  ext_data_control_source_v1_add_listener(dataSource, &dataControlSourceListener, this);
  for (const auto &mime : mimes) {
    ext_data_control_source_v1_offer(dataSource, mime.c_str());
  }
  ownSelection = true;
  ext_data_control_device_v1_set_selection(dataControlDevice, dataSource);
  wl_display_flush(display);
  LOG_DEBUG("clipboard: offering %zu mime type(s) on the wayland selection", mimes.size());
  return true;
}

bool WlrComputer::Impl::getLocalClipboard(IClipboard *clipboard) const
{
  if (!clipboard || !clipboardCache) {
    return false;
  }
  return IClipboard::copy(clipboard, clipboardCache.get());
}

void WlrComputer::Impl::sendClipboardEvent(EventTypes type, ClipboardID id)
{
  auto *info = static_cast<IComputer::ClipboardInfo *>(malloc(sizeof(IComputer::ClipboardInfo)));
  if (info == nullptr) {
    LOG_ERR("malloc failed for ClipboardInfo");
    return;
  }
  info->m_id = id;
  info->m_sequenceNumber = sequenceNumber;
  sendEvent(type, info);
}

void WlrComputer::Impl::fakeKey(std::uint32_t keycode, bool isDown)
{
  if (!virtualKeyboard) {
    ensureVirtualDevices();
  }
  if (!virtualKeyboard) {
    return;
  }
  keyState->updateXkbState(keycode + 8, isDown);
  zwp_virtual_keyboard_v1_key(virtualKeyboard, nowMs(), keycode, isDown ? 1 : 0);
  sendVirtualModifiers();
  wl_display_flush(display);
}

void WlrComputer::Impl::fakeMouseButton(ButtonID id, bool press)
{
  if (!virtualPointer) {
    ensureVirtualDevices();
  }
  if (!virtualPointer) {
    return;
  }
  std::uint32_t code = kBtnLeft;
  switch (id) {
  case kButtonLeft:
    code = kBtnLeft;
    break;
  case kButtonMiddle:
    code = kBtnMiddle;
    break;
  case kButtonRight:
    code = kBtnRight;
    break;
  default:
    code = kBtnLeft + (static_cast<std::uint32_t>(id) - 1);
    break;
  }
  zwlr_virtual_pointer_v1_button(
      virtualPointer, nowMs(), code, press ? WL_POINTER_BUTTON_STATE_PRESSED : WL_POINTER_BUTTON_STATE_RELEASED
  );
  zwlr_virtual_pointer_v1_frame(virtualPointer);
  wl_display_flush(display);
}

void WlrComputer::Impl::fakeMouseMove(int32_t x, int32_t y)
{
  if (!virtualPointer) {
    ensureVirtualDevices();
  }
  if (!virtualPointer) {
    return;
  }
  const int32_t relX = std::clamp(x, 0, std::max(shapeW - 1, 0));
  const int32_t relY = std::clamp(y, 0, std::max(shapeH - 1, 0));
  zwlr_virtual_pointer_v1_motion_absolute(
      virtualPointer, nowMs(), static_cast<std::uint32_t>(relX), static_cast<std::uint32_t>(relY),
      static_cast<std::uint32_t>(std::max(shapeW, 1)), static_cast<std::uint32_t>(std::max(shapeH, 1))
  );
  zwlr_virtual_pointer_v1_frame(virtualPointer);
  wl_display_flush(display);
}

void WlrComputer::Impl::fakeMouseRelativeMove(int32_t dx, int32_t dy)
{
  if (!virtualPointer) {
    ensureVirtualDevices();
  }
  if (!virtualPointer) {
    return;
  }
  zwlr_virtual_pointer_v1_motion(virtualPointer, nowMs(), wl_fixed_from_double(dx), wl_fixed_from_double(dy));
  zwlr_virtual_pointer_v1_frame(virtualPointer);
  wl_display_flush(display);
}

void WlrComputer::Impl::fakeMouseWheel(ScrollDelta delta)
{
  if (!virtualPointer) {
    ensureVirtualDevices();
  }
  if (!virtualPointer || (delta.x == 0 && delta.y == 0)) {
    return;
  }
  const std::uint32_t time = nowMs();
  zwlr_virtual_pointer_v1_axis_source(virtualPointer, WL_POINTER_AXIS_SOURCE_WHEEL);

  auto emitAxis = [&](std::uint32_t axis, int32_t units120) {
    const int32_t clicks = units120 / 120;
    if (clicks == 0) {
      return;
    }
    // wl_pointer.axis: positive is down/right, one wheel click is 10 units in
    // the classic convention (15 units also seen); niri/deskflow only care
    // about click granularity here.
    zwlr_virtual_pointer_v1_axis_discrete(virtualPointer, time, axis, wl_fixed_from_double(clicks * 15.0), clicks);
  };

  if (delta.y != 0) {
    // Deskflow: positive y is wheel up; Wayland: positive axis is down
    emitAxis(WL_POINTER_AXIS_VERTICAL_SCROLL, -delta.y);
  }
  if (delta.x != 0) {
    emitAxis(WL_POINTER_AXIS_HORIZONTAL_SCROLL, delta.x);
  }
  zwlr_virtual_pointer_v1_frame(virtualPointer);
  wl_display_flush(display);
}

// ---------------------------------------------------------------------------
// layout and barriers
// ---------------------------------------------------------------------------

void WlrComputer::Impl::updateLayout()
{
  std::vector<std::tuple<int32_t, int32_t, int32_t, int32_t>> rects;
  for (const auto &output : outputs) {
    if (output->hasLogical) {
      rects.emplace_back(output->x, output->y, output->w, output->h);
    }
  }
  if (rects.empty()) {
    return;
  }
  std::sort(rects.begin(), rects.end());

  int32_t minX = std::numeric_limits<int32_t>::max();
  int32_t minY = std::numeric_limits<int32_t>::max();
  int32_t maxX = std::numeric_limits<int32_t>::min();
  int32_t maxY = std::numeric_limits<int32_t>::min();
  for (const auto &[x, y, w, h] : rects) {
    minX = std::min(minX, x);
    minY = std::min(minY, y);
    maxX = std::max(maxX, x + w);
    maxY = std::max(maxY, y + h);
  }
  const int32_t newW = std::max(maxX - minX, 1);
  const int32_t newH = std::max(maxY - minY, 1);

  const bool layoutChanged = rects != lastLayout;
  const bool shapeChanged = !shapeInitialized || newW != shapeW || newH != shapeH;

  if (layoutChanged) {
    LOG_DEBUG("wayland wlr backend: layout bounding box %dx%d at %d,%d", newW, newH, minX, minY);
  }
  layoutMinX = minX;
  layoutMinY = minY;
  shapeX = 0;
  shapeY = 0;
  shapeW = newW;
  shapeH = newH;

  if (!shapeInitialized) {
    cursorX = shapeW / 2;
    cursorY = shapeH / 2;
    shapeInitialized = true;
  } else if (shapeChanged) {
    cursorX = std::clamp(cursorX, 0, shapeW - 1);
    cursorY = std::clamp(cursorY, 0, shapeH - 1);
  }

  if (shapeChanged) {
    LOG_INFO("wayland wlr backend: screen layout %dx%d", shapeW, shapeH);
    sendEvent(EventTypes::ComputerShapeChanged, nullptr);
  }

  if (layoutChanged) {
    lastLayout = std::move(rects);
    if (enabled) {
      if (captured) {
        rebuildPending = true;
      } else {
        rebuildBarriers();
      }
    }
  }
}

void WlrComputer::Impl::setInputRegion(wl_surface *surface, const Strip *strip)
{
  if (!strip) {
    wl_surface_set_input_region(surface, nullptr);
    return;
  }
  wl_region *region = wl_compositor_create_region(compositor);
  if (!region) {
    return;
  }
  wl_region_add(region, strip->x, strip->y, strip->w, strip->h);
  wl_surface_set_input_region(surface, region);
  wl_region_destroy(region);
}

bool WlrComputer::Impl::attachBarrierBuffer(Barrier *barrier)
{
  const int32_t w = static_cast<int32_t>(barrier->width);
  const int32_t h = static_cast<int32_t>(barrier->height);
  const size_t size = static_cast<size_t>(w) * static_cast<size_t>(h) * 4;
  int fd = createShmFile(size);
  if (fd < 0) {
    LOG_ERR("wayland wlr backend: failed to create barrier buffer file: %s", strerror(errno));
    return false;
  }
  void *data = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (data == MAP_FAILED) {
    LOG_ERR("wayland wlr backend: failed to map barrier buffer: %s", strerror(errno));
    close(fd);
    return false;
  }
  // Zeroed ARGB is fully transparent, so the barrier is invisible.
  memset(data, 0, size);

  wl_shm_pool *pool = wl_shm_create_pool(shm, fd, static_cast<int32_t>(size));
  barrier->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_ARGB8888);
  wl_shm_pool_destroy(pool);
  close(fd);
  if (!barrier->buffer) {
    munmap(data, size);
    return false;
  }
  wl_buffer_add_listener(barrier->buffer, &bufferListener, barrier);
  barrier->shmData = data;
  barrier->shmSize = size;

  wl_surface_attach(barrier->surface, barrier->buffer, 0, 0);
  if (wl_surface_get_version(barrier->surface) >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION) {
    wl_surface_damage_buffer(barrier->surface, 0, 0, w, h);
  } else {
    wl_surface_damage(barrier->surface, 0, 0, w, h);
  }
  return true;
}

bool WlrComputer::Impl::isOuterEdge(const Output *output, Edge edge) const
{
  for (const auto &otherPtr : outputs) {
    const Output *other = otherPtr.get();
    if (other == output || !other->hasLogical) {
      continue;
    }
    switch (edge) {
    case Edge::Left:
      if (other->x + other->w == output->x && output->y < other->y + other->h && other->y < output->y + output->h) {
        return false;
      }
      break;
    case Edge::Right:
      if (other->x == output->x + output->w && output->y < other->y + other->h && other->y < output->y + output->h) {
        return false;
      }
      break;
    case Edge::Top:
      if (other->y + other->h == output->y && output->x < other->x + other->w && other->x < output->x + output->w) {
        return false;
      }
      break;
    case Edge::Bottom:
      if (other->y == output->y + output->h && output->x < other->x + other->w && other->x < output->x + output->w) {
        return false;
      }
      break;
    }
  }
  return true;
}

WlrComputer::Impl::Barrier *WlrComputer::Impl::createBarrier(Output *output, Edge edge)
{
  if (!output->hasLogical || !compositor || !layerShell) {
    return nullptr;
  }

  auto barrier = std::make_unique<Barrier>();
  Barrier *b = barrier.get();
  b->impl = this;
  b->edge = edge;
  b->output = output;

  std::uint32_t anchor = 0;
  const int32_t depthX = std::min<int32_t>(kBarrierDepth, std::max(output->w, 1));
  const int32_t depthY = std::min<int32_t>(kBarrierDepth, std::max(output->h, 1));
  switch (edge) {
  case Edge::Left:
    b->originX = output->x;
    b->originY = output->y;
    b->width = static_cast<std::uint32_t>(depthX);
    b->height = static_cast<std::uint32_t>(output->h);
    anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT | ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP;
    b->strip = {0, 0, 1, output->h};
    break;
  case Edge::Right:
    b->originX = output->x + output->w - depthX;
    b->originY = output->y;
    b->width = static_cast<std::uint32_t>(depthX);
    b->height = static_cast<std::uint32_t>(output->h);
    anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_RIGHT | ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP;
    b->strip = {depthX - 1, 0, 1, output->h};
    break;
  case Edge::Top:
    b->originX = output->x;
    b->originY = output->y;
    b->width = static_cast<std::uint32_t>(output->w);
    b->height = static_cast<std::uint32_t>(depthY);
    anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_TOP | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
    b->strip = {0, 0, output->w, 1};
    break;
  case Edge::Bottom:
    b->originX = output->x;
    b->originY = output->y + output->h - depthY;
    b->width = static_cast<std::uint32_t>(output->w);
    b->height = static_cast<std::uint32_t>(depthY);
    anchor = ZWLR_LAYER_SURFACE_V1_ANCHOR_BOTTOM | ZWLR_LAYER_SURFACE_V1_ANCHOR_LEFT;
    b->strip = {0, depthY - 1, output->w, 1};
    break;
  }

  b->surface = wl_compositor_create_surface(compositor);
  if (!b->surface) {
    return nullptr;
  }
  wl_surface_add_listener(b->surface, &surfaceListener, b);

  b->layerSurface = zwlr_layer_shell_v1_get_layer_surface(
      layerShell, b->surface, output->wlOutput, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY, "deskflow-barrier"
  );
  if (!b->layerSurface) {
    wl_surface_destroy(b->surface);
    return nullptr;
  }
  zwlr_layer_surface_v1_add_listener(b->layerSurface, &layerSurfaceListener, b);
  zwlr_layer_surface_v1_set_anchor(b->layerSurface, anchor);
  zwlr_layer_surface_v1_set_size(b->layerSurface, b->width, b->height);
  zwlr_layer_surface_v1_set_exclusive_zone(b->layerSurface, -1);
  zwlr_layer_surface_v1_set_keyboard_interactivity(b->layerSurface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE);
  zwlr_layer_surface_v1_set_margin(b->layerSurface, 0, 0, 0, 0);
  setInputRegion(b->surface, &b->strip);
  // Initial commit without a buffer: the compositor answers with configure.
  wl_surface_commit(b->surface);

  barrierBySurface[b->surface] = b;
  barriers.push_back(std::move(barrier));
  LOG_DEBUG(
      "barrier (%s) on %s at %dx%d+%d+%d", edgeName(edge), output->name.c_str(), b->width, b->height, b->originX,
      b->originY
  );
  return b;
}

void WlrComputer::Impl::destroyBarrier(Barrier *barrier)
{
  if (!barrier) {
    return;
  }
  if (barrier->surface) {
    barrierBySurface.erase(barrier->surface);
  }
  if (hoverBarrier == barrier) {
    hoverBarrier = nullptr;
    pointerOnBarrier = false;
  }
  if (barrier->buffer) {
    wl_buffer_destroy(barrier->buffer);
    barrier->buffer = nullptr;
  }
  if (barrier->shmData) {
    munmap(barrier->shmData, barrier->shmSize);
    barrier->shmData = nullptr;
  }
  if (barrier->layerSurface) {
    zwlr_layer_surface_v1_destroy(barrier->layerSurface);
    barrier->layerSurface = nullptr;
  }
  if (barrier->surface) {
    wl_surface_destroy(barrier->surface);
    barrier->surface = nullptr;
  }
}

void WlrComputer::Impl::removeBarrier(Barrier *barrier)
{
  if (!barrier) {
    return;
  }
  if (captured && captureBarrier == barrier) {
    endCapture(cursorX, cursorY);
  }
  destroyBarrier(barrier);
  barriers.erase(
      std::remove_if(barriers.begin(), barriers.end(), [barrier](const auto &b) { return b.get() == barrier; }),
      barriers.end()
  );
}

void WlrComputer::Impl::destroyBarriers()
{
  if (captured) {
    endCapture(cursorX, cursorY);
  }
  hoverBarrier = nullptr;
  pointerOnBarrier = false;
  for (auto &barrier : barriers) {
    destroyBarrier(barrier.get());
  }
  barriers.clear();
  barrierBySurface.clear();
  if (display) {
    wl_display_flush(display);
  }
}

void WlrComputer::Impl::rebuildBarriers()
{
  if (captured) {
    rebuildPending = true;
    return;
  }
  rebuildPending = false;
  destroyBarriers();
  if (!enabled || activeSides == 0) {
    return;
  }

  using enum DirectionMask;
  const std::array<std::pair<std::uint32_t, Edge>, 4> sides = {{
      {static_cast<std::uint32_t>(LeftMask), Edge::Left},
      {static_cast<std::uint32_t>(RightMask), Edge::Right},
      {static_cast<std::uint32_t>(TopMask), Edge::Top},
      {static_cast<std::uint32_t>(BottomMask), Edge::Bottom},
  }};

  for (auto &output : outputs) {
    if (!output->hasLogical) {
      continue;
    }
    for (const auto &[mask, edge] : sides) {
      if ((activeSides & mask) == 0 || !isOuterEdge(output.get(), edge)) {
        continue;
      }
      createBarrier(output.get(), edge);
    }
  }
  LOG_INFO(
      "wayland wlr backend: armed %zu barrier surface(s) for sides %s", barriers.size(),
      sidesMaskToString(activeSides).c_str()
  );
  wl_display_flush(display);
}

void WlrComputer::Impl::onLayerConfigure(
    Barrier *barrier, std::uint32_t serial, std::uint32_t width, std::uint32_t height
)
{
  zwlr_layer_surface_v1_ack_configure(barrier->layerSurface, serial);
  if (width != 0 && height != 0 && (width != barrier->width || height != barrier->height)) {
    LOG_DEBUG("barrier configure suggests %ux%u (asked for %ux%u)", width, height, barrier->width, barrier->height);
  }
  if (!barrier->configured) {
    barrier->configured = true;
    attachBarrierBuffer(barrier);
  }
  wl_surface_commit(barrier->surface);
}

void WlrComputer::Impl::onLayerClosed(Barrier *barrier)
{
  LOG_DEBUG("barrier surface closed by compositor");
  removeBarrier(barrier);
}

// ---------------------------------------------------------------------------
// capture
// ---------------------------------------------------------------------------

void WlrComputer::Impl::pointerPosition(const Barrier *barrier, double sx, double sy, int32_t &gx, int32_t &gy) const
{
  gx = barrier->originX + static_cast<int32_t>(std::llround(sx)) - layoutMinX;
  gy = barrier->originY + static_cast<int32_t>(std::llround(sy)) - layoutMinY;
  gx = std::clamp(gx, 0, std::max(shapeW - 1, 0));
  gy = std::clamp(gy, 0, std::max(shapeH - 1, 0));
}

std::pair<double, double> WlrComputer::Impl::releaseHint(const Barrier *barrier, int32_t targetX, int32_t targetY) const
{
  double lx = static_cast<double>(targetX + layoutMinX - barrier->originX);
  double ly = static_cast<double>(targetY + layoutMinY - barrier->originY);
  const double maxx = static_cast<double>(barrier->width) - 1.0;
  const double maxy = static_cast<double>(barrier->height) - 1.0;
  switch (barrier->edge) {
  case Edge::Left:
    lx = std::clamp(kReleaseInset, 0.0, maxx);
    ly = std::clamp(ly, 0.0, maxy);
    break;
  case Edge::Right:
    lx = std::clamp(maxx - kReleaseInset, 0.0, maxx);
    ly = std::clamp(ly, 0.0, maxy);
    break;
  case Edge::Top:
    lx = std::clamp(lx, 0.0, maxx);
    ly = std::clamp(kReleaseInset, 0.0, maxy);
    break;
  case Edge::Bottom:
    lx = std::clamp(lx, 0.0, maxx);
    ly = std::clamp(maxy - kReleaseInset, 0.0, maxy);
    break;
  }
  return {lx, ly};
}

void WlrComputer::Impl::beginCapture()
{
  if (captured) {
    return;
  }
  if (!enabled) {
    LOG_WARN("wayland wlr backend: input capture requested while disabled");
    return;
  }
  if (!pointerOnBarrier || !hoverBarrier) {
    LOG_WARN("wayland wlr backend: cannot capture input, the pointer is not on a barrier");
    return;
  }

  Barrier *barrier = hoverBarrier;
  captureBarrier = barrier;
  captured = true;

  LOG_INFO(
      "capturing input on the %s edge of %s at %d,%d", edgeName(barrier->edge), barrier->output->name.c_str(), cursorX,
      cursorY
  );

  if (pointer) {
    if (pointerConstraints) {
      lockedPointer = zwp_pointer_constraints_v1_lock_pointer(
          pointerConstraints, barrier->surface, pointer, nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT
      );
      zwp_locked_pointer_v1_add_listener(lockedPointer, &lockedPointerListener, this);
    }
    ensureRelativePointer();
    if (lastEnterSerial != 0) {
      // A locked pointer still draws a cursor; hide it while the remote
      // computer owns the input.
      wl_pointer_set_cursor(pointer, lastEnterSerial, nullptr, 0, 0);
    }
  }

  if (shortcutInhibitManager && seat) {
    shortcutInhibitor =
        zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(shortcutInhibitManager, barrier->surface, seat);
    zwp_keyboard_shortcuts_inhibitor_v1_add_listener(shortcutInhibitor, &shortcutInhibitorListener, this);
  }

  // Exclusive keyboard focus lets keystrokes reach the remote screen; the
  // whole surface takes input while the pointer is locked to it.
  zwlr_layer_surface_v1_set_keyboard_interactivity(
      barrier->layerSurface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE
  );
  setInputRegion(barrier->surface, nullptr);
  wl_surface_commit(barrier->surface);
  wl_display_flush(display);

  bufferDX = 0;
  bufferDY = 0;
  frameValue120X = frameValue120Y = 0;
  frameAxisX = frameAxisY = 0;
  scrollAccumX = scrollAccumY = 0;
  lastPressed = kKeyNone;
  stopRepeat();
  keyState->clearStaleModifiers();

  // Forward the motion seen since the pointer reached the barrier; it was
  // captured before the lock was active so it would otherwise be lost.
  bufferDX += preCaptureDX;
  bufferDY += preCaptureDY;
  preCaptureDX = preCaptureDY = 0;
  flushSecondaryMotion();
}

void WlrComputer::Impl::releasePointerLock()
{
  if (!lockedPointer) {
    return;
  }
  destroyingLock = true;
  zwp_locked_pointer_v1_destroy(lockedPointer);
  lockedPointer = nullptr;
  destroyingLock = false;
}

void WlrComputer::Impl::endCapture(int32_t targetX, int32_t targetY)
{
  if (!captured) {
    return;
  }
  LOG_INFO("releasing input capture");
  stopRepeat();
  lastPressed = kKeyNone;

  Barrier *barrier = captureBarrier;
  if (barrier) {
    if (lockedPointer) {
      const auto [hx, hy] = releaseHint(barrier, targetX, targetY);
      zwp_locked_pointer_v1_set_cursor_position_hint(lockedPointer, wl_fixed_from_double(hx), wl_fixed_from_double(hy));
      wl_surface_commit(barrier->surface);
      releasePointerLock();
    }
    zwlr_layer_surface_v1_set_keyboard_interactivity(
        barrier->layerSurface, ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE
    );
    setInputRegion(barrier->surface, &barrier->strip);
    wl_surface_commit(barrier->surface);
  }
  if (relativePointer) {
    zwp_relative_pointer_v1_destroy(relativePointer);
    relativePointer = nullptr;
  }
  if (shortcutInhibitor) {
    zwp_keyboard_shortcuts_inhibitor_v1_destroy(shortcutInhibitor);
    shortcutInhibitor = nullptr;
  }
  if (pointer && lastEnterSerial != 0) {
    wl_pointer_set_cursor(pointer, lastEnterSerial, nullptr, 0, 0);
  }
  wl_display_flush(display);

  captured = false;
  captureBarrier = nullptr;
  pointerOnBarrier = false;
  hoverBarrier = nullptr;
  preCaptureDX = preCaptureDY = 0;
  buttons.reset();
  keyState->clearStaleModifiers();

  if (rebuildPending) {
    rebuildBarriers();
  }
}

// ---------------------------------------------------------------------------
// protocol event handlers
// ---------------------------------------------------------------------------

void WlrComputer::Impl::onPointerEnter(wl_surface *surface, double sx, double sy, std::uint32_t serial)
{
  lastEnterSerial = serial;
  auto it = barrierBySurface.find(surface);
  if (it == barrierBySurface.end()) {
    return;
  }
  hoverBarrier = it->second;
  pointerOnBarrier = true;
  pointerSurfaceX = sx;
  pointerSurfaceY = sy;
  preCaptureDX = preCaptureDY = 0;
  LOG_DEBUG("pointer entered %s barrier at %.1f,%.1f", edgeName(hoverBarrier->edge), sx, sy);
  if (!captured) {
    int32_t gx = 0;
    int32_t gy = 0;
    pointerPosition(hoverBarrier, sx, sy, gx, gy);
    cursorX = gx;
    cursorY = gy;
    sendEvent(EventTypes::PrimaryComputerMotionOnPrimary, IPrimaryComputer::MotionInfo::alloc(gx, gy));
  }
}

void WlrComputer::Impl::onPointerLeave(wl_surface *surface)
{
  auto it = barrierBySurface.find(surface);
  if (it == barrierBySurface.end() || it->second != hoverBarrier) {
    return;
  }
  LOG_DEBUG("pointer left %s barrier", edgeName(hoverBarrier->edge));
  if (!captured) {
    hoverBarrier = nullptr;
    pointerOnBarrier = false;
    preCaptureDX = preCaptureDY = 0;
  }
}

void WlrComputer::Impl::onPointerMotion(double sx, double sy)
{
  pointerSurfaceX = sx;
  pointerSurfaceY = sy;
  if (captured || !hoverBarrier || !pointerOnBarrier) {
    return;
  }
  int32_t gx = 0;
  int32_t gy = 0;
  pointerPosition(hoverBarrier, sx, sy, gx, gy);
  cursorX = gx;
  cursorY = gy;
  sendEvent(EventTypes::PrimaryComputerMotionOnPrimary, IPrimaryComputer::MotionInfo::alloc(gx, gy));
}

void WlrComputer::Impl::onPointerButton(std::uint32_t button, std::uint32_t state)
{
  ButtonID buttonID = kButtonNone;
  switch (button) {
  case kBtnLeft:
    buttonID = kButtonLeft;
    break;
  case kBtnRight:
    buttonID = kButtonRight;
    break;
  case kBtnMiddle:
    buttonID = kButtonMiddle;
    break;
  case kBtnExtra0:
    buttonID = kButtonExtra0;
    break;
  case kBtnExtra1:
    buttonID = kButtonExtra1;
    break;
  default:
    break;
  }
  if (buttonID == kButtonNone) {
    LOG_DEBUG("event: button not recognized (%u)", button);
    return;
  }
  const bool pressed = state == WL_POINTER_BUTTON_STATE_PRESSED;
  buttons.set(buttonID, pressed);
  const KeyModifierMask mask = keyState->pollActiveModifiers();
  LOG_VERBOSE("event: button %s button=%d mask=0x%x", pressed ? "press" : "release", buttonID, mask);
  sendEvent(
      pressed ? EventTypes::PrimaryComputerButtonDown : EventTypes::PrimaryComputerButtonUp,
      IPrimaryComputer::ButtonInfo::alloc(buttonID, mask)
  );
}

void WlrComputer::Impl::onPointerAxis(std::uint32_t axis, double value)
{
  if (!captured) {
    return;
  }
  if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
    // Wayland: positive is down; Deskflow: positive is up
    frameAxisY += -value;
  } else if (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
    frameAxisX += value;
  }
}

void WlrComputer::Impl::onPointerAxisValue120(std::uint32_t axis, int32_t value120)
{
  if (!captured) {
    return;
  }
  if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
    frameValue120Y += -static_cast<double>(value120);
  } else if (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
    frameValue120X += static_cast<double>(value120);
  }
}

void WlrComputer::Impl::onPointerFrame()
{
  double x = frameValue120X;
  double y = frameValue120Y;
  if (x == 0 && y == 0) {
    // Continuous wl_pointer.axis only: about 10 surface units per wheel click.
    x = frameAxisX * (120.0 / 10.0);
    y = frameAxisY * (120.0 / 10.0);
  }
  frameValue120X = frameValue120Y = 0;
  frameAxisX = frameAxisY = 0;
  if (!captured) {
    scrollAccumX = scrollAccumY = 0;
    return;
  }
  scrollAccumX += x;
  scrollAccumY += y;

  const auto wholeX = static_cast<int32_t>(std::trunc(scrollAccumX / 120.0)) * 120;
  const auto wholeY = static_cast<int32_t>(std::trunc(scrollAccumY / 120.0)) * 120;
  if (wholeX != 0 || wholeY != 0) {
    scrollAccumX -= wholeX;
    scrollAccumY -= wholeY;
    LOG_VERBOSE("event: wheel %+d,%+d", wholeX, wholeY);
    sendEvent(EventTypes::PrimaryComputerWheel, IPrimaryComputer::WheelInfo::alloc(wholeX, wholeY));
  }
}

void WlrComputer::Impl::ensureRelativePointer()
{
  if (relativePointer || !relativePointerManager || !pointer) {
    return;
  }
  relativePointer = zwp_relative_pointer_manager_v1_get_relative_pointer(relativePointerManager, pointer);
  zwp_relative_pointer_v1_add_listener(relativePointer, &relativePointerListener, this);
  wl_display_flush(display);
}

void WlrComputer::Impl::flushSecondaryMotion()
{
  const auto pixelDX = static_cast<int32_t>(std::trunc(bufferDX));
  const auto pixelDY = static_cast<int32_t>(std::trunc(bufferDY));
  if (pixelDX != 0 || pixelDY != 0) {
    bufferDX -= pixelDX;
    bufferDY -= pixelDY;
    sendEvent(EventTypes::PrimaryComputerMotionOnSecondary, IPrimaryComputer::MotionInfo::alloc(pixelDX, pixelDY));
  }
}

void WlrComputer::Impl::onRelativeMotion(double dx, double dy)
{
  if (!std::isfinite(dx) || !std::isfinite(dy)) {
    return;
  }
  if (!captured) {
    // Buffer motion while the pointer is on a barrier so nothing is lost if
    // the server decides to switch to a client.
    if (pointerOnBarrier) {
      preCaptureDX += dx;
      preCaptureDY += dy;
    }
    return;
  }
  bufferDX += dx;
  bufferDY += dy;
  flushSecondaryMotion();
}

void WlrComputer::Impl::onLocked()
{
  LOG_DEBUG("pointer lock active");
}

void WlrComputer::Impl::onUnlocked()
{
  if (destroyingLock || !captured) {
    return;
  }
  LOG_WARN("wayland wlr backend: compositor released the pointer lock, trying to re-acquire");
  releasePointerLock();
  if (captureBarrier && pointer && pointerConstraints) {
    lockedPointer = zwp_pointer_constraints_v1_lock_pointer(
        pointerConstraints, captureBarrier->surface, pointer, nullptr, ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT
    );
    zwp_locked_pointer_v1_add_listener(lockedPointer, &lockedPointerListener, this);
    wl_display_flush(display);
  }
}

void WlrComputer::Impl::onKeyboardKeymap(std::uint32_t format, std::int32_t fd, std::uint32_t size)
{
  if (fd < 0) {
    return;
  }
  if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && size > 0) {
    keyState->init(fd, size);
    LOG_DEBUG("received xkb keymap from the compositor (%u bytes)", size);
    if (virtualKeyboard) {
      sendVirtualKeymap();
    }
  } else {
    LOG_WARN("wayland wlr backend: unsupported keymap format %u", format);
  }
  close(fd);
}

void WlrComputer::Impl::onKeyboardEnter(wl_array *keys)
{
  LOG_DEBUG("keyboard focus entered");
  if (!keys || !captured) {
    return;
  }
  const auto count = keys->size / sizeof(std::uint32_t);
  const auto *pressed = static_cast<const std::uint32_t *>(keys->data);
  for (size_t i = 0; i < count; i++) {
    pressKey(pressed[i]);
  }
}

void WlrComputer::Impl::onKeyboardLeave()
{
  if (captured) {
    LOG_WARN("wayland wlr backend: keyboard focus left while capturing input");
    stopRepeat();
    lastPressed = kKeyNone;
  }
}

void WlrComputer::Impl::onKeyboardKey(std::uint32_t key, std::uint32_t state)
{
  const bool pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;
  if (pressed) {
    pressKey(key);
  } else {
    releaseKey(key);
  }
}

void WlrComputer::Impl::onKeyboardModifiers(
    std::uint32_t depressed, std::uint32_t latched, std::uint32_t locked, std::uint32_t group
)
{
  (void)depressed;
  (void)latched;
  (void)group;
  if (keyState) {
    keyState->updateLockedModifiers(locked);
  }
}

void WlrComputer::Impl::onKeyboardRepeatInfo(std::int32_t rate, std::int32_t delay)
{
  repeatRate = rate;
  repeatDelay = delay;
  LOG_DEBUG("keyboard repeat info: rate=%u delay=%u", rate, delay);
}

void WlrComputer::Impl::pressKey(std::uint32_t keycode)
{
  if (!keyState) {
    return;
  }
  const std::uint32_t keyval = keycode + 8;
  const KeyID keyid = keyState->mapKeyFromKeyval(keyval);
  const auto keybutton = static_cast<KeyButton>(keyval);
  keyState->updateXkbState(keyval, true);
  const KeyModifierMask mask = keyState->pollActiveModifiers();
  const bool repeat = lastPressed == keyid && keyid != kKeyNone;
  lastPressed = keyid;

  LOG_VERBOSE("event: key press keycode=%d keyid=%d mask=0x%x%s", keycode, keyid, mask, repeat ? " (repeat)" : "");
  if (keyid != kKeyNone) {
    keyState->sendKeyEvent(q->getEventTarget(), true, repeat, keyid, mask, 1, keybutton);
    startRepeat(keyid, keybutton);
  }
}

void WlrComputer::Impl::releaseKey(std::uint32_t keycode)
{
  if (!keyState) {
    return;
  }
  const std::uint32_t keyval = keycode + 8;
  const KeyID keyid = keyState->mapKeyFromKeyval(keyval);
  const auto keybutton = static_cast<KeyButton>(keyval);
  keyState->updateXkbState(keyval, false);
  const KeyModifierMask mask = keyState->pollActiveModifiers();
  if (repeatKey == keyid) {
    stopRepeat();
  }
  lastPressed = kKeyNone;

  LOG_VERBOSE("event: key release keycode=%d keyid=%d mask=0x%x", keycode, keyid, mask);
  if (keyid != kKeyNone) {
    keyState->sendKeyEvent(q->getEventTarget(), false, false, keyid, mask, 1, keybutton);
  }
}

void WlrComputer::Impl::stopRepeat()
{
  repeatKey = kKeyNone;
  if (repeatTimer) {
    events->removeHandler(EventTypes::Timer, repeatTimer);
    events->deleteTimer(repeatTimer);
    repeatTimer = nullptr;
  }
}

void WlrComputer::Impl::startRepeat(KeyID keyid, KeyButton button)
{
  stopRepeat();
  if (keyid == kKeyNone || repeatRate == 0) {
    return;
  }
  repeatKey = keyid;
  repeatButton = button;
  repeatTimer = events->newOneShotTimer(static_cast<double>(repeatDelay) / 1000.0, nullptr);
  events->addHandler(EventTypes::Timer, repeatTimer, [this](const Event &) { onRepeatTimer(); });
}

void WlrComputer::Impl::onRepeatTimer()
{
  if (!captured || repeatKey == kKeyNone) {
    stopRepeat();
    return;
  }
  const KeyID keyid = repeatKey;
  const KeyButton button = repeatButton;
  const KeyModifierMask mask = keyState->pollActiveModifiers();
  keyState->sendKeyEvent(q->getEventTarget(), true, true, keyid, mask, 1, button);

  // reschedule
  events->removeHandler(EventTypes::Timer, repeatTimer);
  events->deleteTimer(repeatTimer);
  repeatTimer = events->newOneShotTimer(1000.0 / static_cast<double>(std::max<std::int32_t>(repeatRate, 1)), nullptr);
  events->addHandler(EventTypes::Timer, repeatTimer, [this](const Event &) { onRepeatTimer(); });
}

// ---------------------------------------------------------------------------
// Deskflow glue
// ---------------------------------------------------------------------------

void WlrComputer::Impl::sendEvent(EventTypes type, void *data)
{
  events->addEvent(Event(type, q->getEventTarget(), data));
}

void WlrComputer::Impl::handleSystemEvent()
{
  if (!display) {
    return;
  }
  if (wl_display_dispatch_pending(display) < 0) {
    LOG_ERR("wayland wlr backend: dispatch error: %s", strerror(errno));
  }
  if (wl_display_flush(display) < 0 && errno != EAGAIN) {
    LOG_ERR("wayland wlr backend: flush error: %s", strerror(errno));
  }
}

// ---------------------------------------------------------------------------
// WlrComputer
// ---------------------------------------------------------------------------

WlrComputer::WlrComputer(bool isPrimary, IEventQueue *eventQueue) : PlatformComputer(eventQueue), m_events(eventQueue)
{
  if (!isPrimary) {
    throw std::runtime_error("wayland wlr backend only supports the primary (server) computer");
  }
  if (std::getenv("WAYLAND_DISPLAY") == nullptr) {
    LOG_WARN("wayland wlr backend: WAYLAND_DISPLAY is not set");
  }
  m_impl = std::make_unique<Impl>(this, eventQueue);
  auto *queueBuffer = new deskflow::WlrEventQueueBuffer(m_impl->display, m_events);
  m_events->adoptBuffer(queueBuffer);
  m_impl->setQueueBuffer(queueBuffer);
  m_events->addHandler(EventTypes::System, m_events->getSystemTarget(), [this](const Event &) {
    m_impl->handleSystemEvent();
  });
  m_impl->finishInit();
}

WlrComputer::~WlrComputer()
{
  m_impl->setQueueBuffer(nullptr);
  m_events->adoptBuffer(nullptr);
  m_events->removeHandler(EventTypes::System, m_events->getSystemTarget());
  m_impl.reset();
}

void *WlrComputer::getEventTarget() const
{
  return const_cast<void *>(static_cast<const void *>(this));
}

bool WlrComputer::getClipboard(ClipboardID id, IClipboard *clipboard) const
{
  if (id != kClipboardClipboard) {
    return false;
  }
  return m_impl->getLocalClipboard(clipboard);
}

void WlrComputer::getShape(std::int32_t &x, std::int32_t &y, std::int32_t &width, std::int32_t &height) const
{
  x = m_impl->shapeX;
  y = m_impl->shapeY;
  width = m_impl->shapeW;
  height = m_impl->shapeH;
}

void WlrComputer::getCursorPos(std::int32_t &x, std::int32_t &y) const
{
  x = m_impl->cursorX;
  y = m_impl->cursorY;
}

void WlrComputer::reconfigure(std::uint32_t activeSides)
{
  LOG_DEBUG("active sides: %s (0x%02x)", sidesMaskToString(activeSides).c_str(), activeSides);
  m_impl->activeSides = activeSides;
  if (m_impl->enabled) {
    m_impl->rebuildBarriers();
  }
}

std::uint32_t WlrComputer::activeSides()
{
  return m_impl->activeSides;
}

void WlrComputer::warpCursor(std::int32_t x, std::int32_t y)
{
  // Applied as the cursor position hint when a capture is released; while on
  // the primary computer the compositor owns the pointer.
  m_impl->cursorX = x;
  m_impl->cursorY = y;
}

std::uint32_t WlrComputer::registerHotKey(KeyID, KeyModifierMask)
{
  static std::uint32_t nextId = 0;
  const std::uint32_t id = std::max(++nextId, 1u);
  if (!m_impl->hotkeyWarningShown) {
    m_impl->hotkeyWarningShown = true;
    LOG_WARN(
        "wayland wlr backend: global hotkeys are not supported; hotkeys only work while the cursor is on a "
        "client computer"
    );
  }
  return id;
}

void WlrComputer::unregisterHotKey(std::uint32_t)
{
}

void WlrComputer::fakeInputBegin()
{
}

void WlrComputer::fakeInputEnd()
{
}

std::int32_t WlrComputer::getJumpZoneSize() const
{
  return 1;
}

bool WlrComputer::isAnyMouseButtonDown(std::uint32_t &buttonID) const
{
  if (m_impl->buttons.none()) {
    return false;
  }
  buttonID = std::countr_zero(m_impl->buttons.to_ulong());
  return true;
}

void WlrComputer::getCursorCenter(std::int32_t &x, std::int32_t &y) const
{
  x = m_impl->shapeX + m_impl->shapeW / 2;
  y = m_impl->shapeY + m_impl->shapeH / 2;
}

void WlrComputer::fakeMouseButton(ButtonID id, bool press)
{
  m_impl->fakeMouseButton(id, press);
}

void WlrComputer::fakeMouseMove(std::int32_t x, std::int32_t y)
{
  m_impl->fakeMouseMove(x, y);
}

void WlrComputer::fakeMouseRelativeMove(std::int32_t dx, std::int32_t dy) const
{
  m_impl->fakeMouseRelativeMove(dx, dy);
}

void WlrComputer::fakeMouseWheel(ScrollDelta delta) const
{
  m_impl->fakeMouseWheel(delta);
}

void WlrComputer::fakeKey(std::uint32_t keycode, bool isDown) const
{
  m_impl->fakeKey(keycode, isDown);
}

void WlrComputer::enable()
{
  m_impl->enabled = true;
  m_impl->ensureVirtualDevices();
  m_impl->rebuildBarriers();
}

void WlrComputer::disable()
{
  if (m_impl->captured) {
    m_impl->endCapture(m_impl->cursorX, m_impl->cursorY);
  }
  m_impl->enabled = false;
  m_impl->activeSides = 0;
  m_impl->destroyBarriers();
  m_impl->destroyVirtualDevices();
}

void WlrComputer::enter()
{
  if (m_impl->captured) {
    m_impl->endCapture(m_impl->cursorX, m_impl->cursorY);
  }
}

bool WlrComputer::canLeave()
{
  return m_impl->captured || m_impl->pointerOnBarrier;
}

void WlrComputer::leave()
{
  m_impl->beginCapture();
}

bool WlrComputer::setClipboard(ClipboardID id, const IClipboard *clipboard)
{
  if (id != kClipboardClipboard) {
    return false;
  }
  return m_impl->setLocalClipboard(clipboard);
}

void WlrComputer::checkClipboards()
{
}

void WlrComputer::openScreensaver(bool)
{
}

void WlrComputer::closeScreensaver()
{
}

void WlrComputer::screensaver(bool)
{
}

void WlrComputer::resetOptions()
{
}

void WlrComputer::setOptions(const OptionsList &options)
{
  for (auto it = options.begin(); it != options.end(); ++it) {
    if (*it == kOptionClipboardSharingSize) {
      ++it;
      if (it == options.end()) {
        break;
      }
      m_impl->maximumClipboardSize = *it;
      LOG_DEBUG("computer received clipboard size limit: %zu KB", m_impl->maximumClipboardSize);
    }
  }
}

void WlrComputer::setSequenceNumber(std::uint32_t seqNum)
{
  m_impl->sequenceNumber = seqNum;
}

bool WlrComputer::isPrimary() const
{
  return true;
}

void WlrComputer::handleSystemEvent(const Event &)
{
  m_impl->handleSystemEvent();
}

void WlrComputer::updateButtons()
{
  m_impl->buttons.reset();
}

IKeyState *WlrComputer::getKeyState() const
{
  return m_impl->keyState;
}

std::string WlrComputer::getSecureInputApp() const
{
  return {};
}
