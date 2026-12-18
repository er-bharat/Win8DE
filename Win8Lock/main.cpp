// Win8Lock - Windows 8 style lockscreen using ext-session-lock-v1.
//
//  * Wayland is spoken directly (libwayland-client): session lock, lock surfaces,
//    shm buffers, keyboard, pointer and touch.
//  * The QML UI (New/main.qml, New/main1.qml) is unchanged. Qt runs on the
//    "offscreen" platform with the software scene graph; every frame is grabbed
//    from the QQuickWindow and copied into the lock surface's shm buffer.
//    Keyboard / pointer / touch input is forwarded to the QML windows.
//  * Passwords are checked with PAM (LockManager).
//
// The session only unlocks after LockManager reports a successful PAM login.

#include "lockmanager.h"

#include <QCoreApplication>
#include <QDebug>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QMouseEvent>
#include <QPainter>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickWindow>
#include <QSettings>
#include <QSGRendererInterface>
#include <QSharedMemory>
#include <QSocketNotifier>
#include <QStandardPaths>
#include <QTimer>

#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon.h>

#include "ext-session-lock-v1-client-protocol.h"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <vector>

// -------------------------------------------------
// Wayland state
// -------------------------------------------------
struct Output {
  uint32_t name = 0; // registry name
  wl_output *output = nullptr;
  wl_surface *surface = nullptr;
  ext_session_lock_surface_v1 *lockSurface = nullptr;
  wl_buffer *buffer = nullptr;
  void *data = nullptr;
  size_t size = 0;
  int w = 0, h = 0;

  QQmlApplicationEngine *engine = nullptr;
  QQuickWindow *window = nullptr;
  bool primary = false; // hosts main.qml (password UI), others host main1.qml
  bool dirty = true;
};

struct State {
  wl_display *display = nullptr;
  wl_registry *registry = nullptr;
  wl_compositor *compositor = nullptr;
  wl_shm *shm = nullptr;
  wl_seat *seat = nullptr;
  wl_keyboard *keyboard = nullptr;
  wl_pointer *pointer = nullptr;
  wl_touch *touch = nullptr;
  ext_session_lock_manager_v1 *manager = nullptr;
  ext_session_lock_v1 *lock = nullptr;
  std::vector<Output *> outputs;

  wl_cursor_theme *cursorTheme = nullptr;
  wl_cursor *cursor = nullptr;
  wl_surface *cursorSurface = nullptr;

  xkb_context *xkb = nullptr;
  xkb_keymap *keymap = nullptr;
  xkb_state *xkbState = nullptr;

  // key repeat (Wayland leaves this to the client)
  int repeatRate = 25;   // keys per second, 0 = off
  int repeatDelay = 600; // ms
  uint32_t repeatKey = 0;
  QTimer *repeatDelayTimer = nullptr;
  QTimer *repeatTimer = nullptr;

  Output *pointerOutput = nullptr;
  QPointF pointerPos;
  Qt::MouseButtons buttons;
  int32_t touchId = -1;

  bool locked = false;       // compositor sent "locked"
  bool lockFinished = false; // compositor sent "finished" (lock is dead)
  bool unlocking = false;
  int exitCode = 0;
};

static State g;

static Output *primaryOutput() {
  for (Output *o : g.outputs)
    if (o->primary && o->window)
      return o;
  return nullptr;
}

// -------------------------------------------------
// Buffers + drawing (QML window -> shm buffer)
// -------------------------------------------------
static void freeBuffer(Output *o) {
  if (o->buffer) {
    wl_buffer_destroy(o->buffer);
    o->buffer = nullptr;
  }
  if (o->data) {
    munmap(o->data, o->size);
    o->data = nullptr;
  }
}

static bool createBuffer(Output *o, int w, int h) {
  freeBuffer(o);
  const int stride = w * 4;
  o->size = size_t(stride) * size_t(h);
  o->w = w;
  o->h = h;

  const int fd = memfd_create("win8lock", MFD_CLOEXEC);
  if (fd < 0)
    return false;
  if (ftruncate(fd, off_t(o->size)) < 0) {
    close(fd);
    return false;
  }
  o->data = mmap(nullptr, o->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  if (o->data == MAP_FAILED) {
    o->data = nullptr;
    close(fd);
    return false;
  }
  wl_shm_pool *pool = wl_shm_create_pool(g.shm, fd, int(o->size));
  o->buffer = wl_shm_pool_create_buffer(pool, 0, w, h, stride,
                                        WL_SHM_FORMAT_XRGB8888);
  wl_shm_pool_destroy(pool);
  close(fd);
  return true;
}

static void render(Output *o) {
  if (!o->buffer || !o->data)
    return;

  QImage img(static_cast<uchar *>(o->data), o->w, o->h, o->w * 4,
             QImage::Format_RGB32);
  QPainter p(&img);
  p.fillRect(img.rect(), Qt::black); // the QML window is transparent in places
  if (o->window) {
    const QImage frame = o->window->grabWindow();
    if (!frame.isNull())
      p.drawImage(QRect(0, 0, o->w, o->h), frame);
  }
  p.end();

  wl_surface_attach(o->surface, o->buffer, 0, 0);
  wl_surface_damage(o->surface, 0, 0, o->w, o->h);
  wl_surface_commit(o->surface);
  o->dirty = false;
}

static void renderDirty(bool force) {
  for (Output *o : g.outputs)
    if (force || o->dirty)
      render(o);
  wl_display_flush(g.display);
}

static void markAllDirty() {
  for (Output *o : g.outputs)
    o->dirty = true;
}

// -------------------------------------------------
// QML windows (one per lock surface)
// -------------------------------------------------
void loadQml(QQmlApplicationEngine *eng, const QUrl &qmlUrl);

static void destroyWindow(Output *o) {
  if (o->window)
    o->window->hide();
  delete o->engine; // also deletes the root window
  o->engine = nullptr;
  o->window = nullptr;
  o->primary = false;
}

static void setupWindow(Output *o, bool primary) {
  o->engine = new QQmlApplicationEngine;
  loadQml(o->engine, QUrl(primary ? "qrc:/New/main.qml" : "qrc:/New/main1.qml"));

  QQuickWindow *w = nullptr;
  if (!o->engine->rootObjects().isEmpty())
    w = qobject_cast<QQuickWindow *>(o->engine->rootObjects().first());
  if (!w) {
    delete o->engine;
    o->engine = nullptr;
    return;
  }

  o->window = w;
  o->primary = primary;
  w->resize(o->w, o->h);
  QObject::connect(w, &QQuickWindow::frameSwapped, w, [o]() { o->dirty = true; });
  w->show();
  w->requestActivate();
}

// If the output hosting the password UI went away, move it to another output.
static void ensurePrimary() {
  if (primaryOutput())
    return;
  for (Output *o : g.outputs) {
    if (o->w > 0 && o->h > 0) {
      destroyWindow(o);
      setupWindow(o, true);
      o->dirty = true;
      return;
    }
  }
}

// -------------------------------------------------
// Unlock
// -------------------------------------------------
static void finishUnlock() {
  if (g.unlocking)
    return;
  g.unlocking = true;
  if (g.lock && !g.lockFinished) {
    if (g.locked)
      ext_session_lock_v1_unlock_and_destroy(g.lock);
    else
      ext_session_lock_v1_destroy(g.lock);
    g.lock = nullptr;
  }
  wl_display_roundtrip(g.display);
  QCoreApplication::exit(g.exitCode);
}

// Called after a successful PAM login. Leave a moment for the QML fade-out.
void scheduleUnlock() { QTimer::singleShot(650, finishUnlock); }

// -------------------------------------------------
// Lock callbacks
// -------------------------------------------------
static void onLocked(void *, ext_session_lock_v1 *) {
  qDebug() << "Session locked";
  g.locked = true;
}

static void onFinished(void *, ext_session_lock_v1 *) {
  qWarning() << "Lock denied/ended by compositor (another locker running?)";
  g.lockFinished = true;
  g.exitCode = 1;
  QCoreApplication::exit(1);
}

static const ext_session_lock_v1_listener lockListener = {onLocked, onFinished};

static void onLockSurfaceConfigure(void *data, ext_session_lock_surface_v1 *ls,
                                   uint32_t serial, uint32_t width,
                                   uint32_t height) {
  auto *o = static_cast<Output *>(data);
  ext_session_lock_surface_v1_ack_configure(ls, serial);

  const int w = int(width), h = int(height);
  if (w <= 0 || h <= 0)
    return;

  const bool first = !o->window;
  if (first || w != o->w || h != o->h) {
    if (!createBuffer(o, w, h))
      return;
    if (first) {
      // The first configured output hosts the password UI, others a plain window.
      setupWindow(o, primaryOutput() == nullptr);
    } else if (o->window) {
      o->window->resize(w, h);
    }
  }
  render(o);
  wl_display_flush(g.display);
}

static const ext_session_lock_surface_v1_listener lockSurfaceListener = {
    onLockSurfaceConfigure};

static void addLockSurface(Output *o) {
  o->surface = wl_compositor_create_surface(g.compositor);
  wl_surface_set_user_data(o->surface, o);
  o->lockSurface =
      ext_session_lock_v1_get_lock_surface(g.lock, o->surface, o->output);
  ext_session_lock_surface_v1_add_listener(o->lockSurface, &lockSurfaceListener, o);
}

static void removeOutput(Output *o) {
  if (g.pointerOutput == o)
    g.pointerOutput = nullptr;
  destroyWindow(o);
  freeBuffer(o);
  if (o->lockSurface)
    ext_session_lock_surface_v1_destroy(o->lockSurface);
  if (o->surface)
    wl_surface_destroy(o->surface);
  wl_output_destroy(o->output);
  g.outputs.erase(std::remove(g.outputs.begin(), g.outputs.end(), o), g.outputs.end());
  delete o;
}

// -------------------------------------------------
// Input -> QML windows
// -------------------------------------------------
static int keysymToQtKey(xkb_keysym_t sym) {
  switch (sym) {
  case XKB_KEY_Return:      return Qt::Key_Return;
  case XKB_KEY_KP_Enter:    return Qt::Key_Enter;
  case XKB_KEY_BackSpace:   return Qt::Key_Backspace;
  case XKB_KEY_Tab:         return Qt::Key_Tab;
  case XKB_KEY_ISO_Left_Tab:return Qt::Key_Backtab;
  case XKB_KEY_Escape:      return Qt::Key_Escape;
  case XKB_KEY_Delete:
  case XKB_KEY_KP_Delete:   return Qt::Key_Delete;
  case XKB_KEY_Insert:      return Qt::Key_Insert;
  case XKB_KEY_Home:        return Qt::Key_Home;
  case XKB_KEY_End:         return Qt::Key_End;
  case XKB_KEY_Left:        return Qt::Key_Left;
  case XKB_KEY_Right:       return Qt::Key_Right;
  case XKB_KEY_Up:          return Qt::Key_Up;
  case XKB_KEY_Down:        return Qt::Key_Down;
  case XKB_KEY_Page_Up:     return Qt::Key_PageUp;
  case XKB_KEY_Page_Down:   return Qt::Key_PageDown;
  case XKB_KEY_Shift_L:
  case XKB_KEY_Shift_R:     return Qt::Key_Shift;
  case XKB_KEY_Control_L:
  case XKB_KEY_Control_R:   return Qt::Key_Control;
  case XKB_KEY_Alt_L:
  case XKB_KEY_Alt_R:       return Qt::Key_Alt;
  case XKB_KEY_Super_L:
  case XKB_KEY_Super_R:     return Qt::Key_Meta;
  case XKB_KEY_Caps_Lock:   return Qt::Key_CapsLock;
  default: break;
  }
  const uint32_t u = xkb_keysym_to_utf32(sym);
  if (u > 0 && u < 0x10000)
    return int(QChar::toUpper(u));
  return Qt::Key_unknown;
}

static Qt::KeyboardModifiers currentModifiers() {
  Qt::KeyboardModifiers m;
  if (!g.xkbState)
    return m;
  auto on = [](const char *n) {
    return xkb_state_mod_name_is_active(g.xkbState, n, XKB_STATE_MODS_EFFECTIVE) > 0;
  };
  if (on(XKB_MOD_NAME_SHIFT)) m |= Qt::ShiftModifier;
  if (on(XKB_MOD_NAME_CTRL))  m |= Qt::ControlModifier;
  if (on(XKB_MOD_NAME_ALT))   m |= Qt::AltModifier;
  if (on(XKB_MOD_NAME_LOGO))  m |= Qt::MetaModifier;
  return m;
}

static void sendKey(uint32_t code, bool pressed, bool autorepeat) {
  Output *o = primaryOutput(); // the password UI always gets the keyboard
  if (!o || !g.xkbState)
    return;

  const xkb_keysym_t sym = xkb_state_key_get_one_sym(g.xkbState, code);
  char buf[16] = {};
  xkb_state_key_get_utf8(g.xkbState, code, buf, sizeof(buf));
  QString text = QString::fromUtf8(buf);
  if (!text.isEmpty() && (text.at(0).unicode() < 0x20 || text.at(0).unicode() == 0x7f))
    text.clear();

  QKeyEvent ev(pressed ? QEvent::KeyPress : QEvent::KeyRelease, keysymToQtKey(sym),
               currentModifiers(), text, autorepeat);
  QCoreApplication::sendEvent(o->window, &ev);
  o->dirty = true;
}

static void onKeymap(void *, wl_keyboard *, uint32_t format, int32_t fd, uint32_t size) {
  if (format == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
    void *map = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map != MAP_FAILED) {
      if (g.xkbState) xkb_state_unref(g.xkbState);
      if (g.keymap) xkb_keymap_unref(g.keymap);
      g.keymap = xkb_keymap_new_from_string(g.xkb, static_cast<const char *>(map),
                                            XKB_KEYMAP_FORMAT_TEXT_V1,
                                            XKB_KEYMAP_COMPILE_NO_FLAGS);
      g.xkbState = g.keymap ? xkb_state_new(g.keymap) : nullptr;
      munmap(map, size);
    }
  }
  close(fd);
}

static void onKbEnter(void *, wl_keyboard *, uint32_t, wl_surface *, wl_array *) {}
static void onKbLeave(void *, wl_keyboard *, uint32_t, wl_surface *) {
  g.repeatDelayTimer->stop();
  g.repeatTimer->stop();
}

static void onKey(void *, wl_keyboard *, uint32_t, uint32_t, uint32_t key, uint32_t state) {
  if (!g.xkbState)
    return;
  const uint32_t code = key + 8;
  const bool pressed = state == WL_KEYBOARD_KEY_STATE_PRESSED;

  sendKey(code, pressed, false);

  if (pressed && g.repeatRate > 0 && xkb_keymap_key_repeats(g.keymap, code)) {
    g.repeatKey = code;
    g.repeatTimer->stop();
    g.repeatDelayTimer->start(g.repeatDelay);
  } else if (!pressed && code == g.repeatKey) {
    g.repeatDelayTimer->stop();
    g.repeatTimer->stop();
  }
}

static void onModifiers(void *, wl_keyboard *, uint32_t, uint32_t depressed,
                        uint32_t latched, uint32_t locked, uint32_t group) {
  if (g.xkbState)
    xkb_state_update_mask(g.xkbState, depressed, latched, locked, 0, 0, group);
}

static void onRepeatInfo(void *, wl_keyboard *, int32_t rate, int32_t delay) {
  g.repeatRate = rate;
  g.repeatDelay = delay;
}

static const wl_keyboard_listener keyboardListener = {
    onKeymap, onKbEnter, onKbLeave, onKey, onModifiers, onRepeatInfo};

// ---- pointer (and touch, treated as a pointer)

static void sendMouse(QEvent::Type type, Qt::MouseButton button) {
  Output *o = g.pointerOutput;
  if (!o || !o->window)
    return;
  QMouseEvent ev(type, g.pointerPos, g.pointerPos, button, g.buttons,
                 currentModifiers());
  QCoreApplication::sendEvent(o->window, &ev);
  o->dirty = true;
}

static void onPtrEnter(void *, wl_pointer *ptr, uint32_t serial, wl_surface *surface,
                       wl_fixed_t x, wl_fixed_t y) {
  g.pointerOutput = static_cast<Output *>(wl_surface_get_user_data(surface));
  g.pointerPos = QPointF(wl_fixed_to_double(x), wl_fixed_to_double(y));
  if (g.cursor) {
    wl_cursor_image *img = g.cursor->images[0];
    wl_pointer_set_cursor(ptr, serial, g.cursorSurface, int32_t(img->hotspot_x),
                          int32_t(img->hotspot_y));
  }
  sendMouse(QEvent::MouseMove, Qt::NoButton);
}

static void onPtrLeave(void *, wl_pointer *, uint32_t, wl_surface *) {
  g.pointerOutput = nullptr;
}

static void onPtrMotion(void *, wl_pointer *, uint32_t, wl_fixed_t x, wl_fixed_t y) {
  g.pointerPos = QPointF(wl_fixed_to_double(x), wl_fixed_to_double(y));
  sendMouse(QEvent::MouseMove, Qt::NoButton);
}

static void onPtrButton(void *, wl_pointer *, uint32_t, uint32_t, uint32_t button,
                        uint32_t state) {
  Qt::MouseButton b = Qt::NoButton;
  switch (button) {
  case 0x110: b = Qt::LeftButton; break;   // BTN_LEFT
  case 0x111: b = Qt::RightButton; break;  // BTN_RIGHT
  case 0x112: b = Qt::MiddleButton; break; // BTN_MIDDLE
  default: return;
  }
  if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
    g.buttons |= b;
    sendMouse(QEvent::MouseButtonPress, b);
  } else {
    g.buttons &= ~Qt::MouseButtons(b);
    sendMouse(QEvent::MouseButtonRelease, b);
  }
}

static void onPtrAxis(void *, wl_pointer *, uint32_t, uint32_t, wl_fixed_t) {}
static void onPtrFrame(void *, wl_pointer *) {}
static void onPtrAxisSource(void *, wl_pointer *, uint32_t) {}
static void onPtrAxisStop(void *, wl_pointer *, uint32_t, uint32_t) {}
static void onPtrAxisDiscrete(void *, wl_pointer *, uint32_t, int32_t) {}

static const wl_pointer_listener pointerListener = {
    onPtrEnter, onPtrLeave, onPtrMotion, onPtrButton, onPtrAxis,
    onPtrFrame, onPtrAxisSource, onPtrAxisStop, onPtrAxisDiscrete};

static void onTouchDown(void *, wl_touch *, uint32_t, uint32_t, wl_surface *surface,
                        int32_t id, wl_fixed_t x, wl_fixed_t y) {
  if (g.touchId >= 0)
    return; // only the first finger
  g.touchId = id;
  g.pointerOutput = static_cast<Output *>(wl_surface_get_user_data(surface));
  g.pointerPos = QPointF(wl_fixed_to_double(x), wl_fixed_to_double(y));
  sendMouse(QEvent::MouseMove, Qt::NoButton);
  g.buttons |= Qt::LeftButton;
  sendMouse(QEvent::MouseButtonPress, Qt::LeftButton);
}

static void onTouchUp(void *, wl_touch *, uint32_t, uint32_t, int32_t id) {
  if (id != g.touchId)
    return;
  g.touchId = -1;
  g.buttons &= ~Qt::MouseButtons(Qt::LeftButton);
  sendMouse(QEvent::MouseButtonRelease, Qt::LeftButton);
}

static void onTouchMotion(void *, wl_touch *, uint32_t, int32_t id, wl_fixed_t x,
                          wl_fixed_t y) {
  if (id != g.touchId)
    return;
  g.pointerPos = QPointF(wl_fixed_to_double(x), wl_fixed_to_double(y));
  sendMouse(QEvent::MouseMove, Qt::NoButton);
}

static void onTouchFrame(void *, wl_touch *) {}
static void onTouchCancel(void *, wl_touch *) {
  if (g.touchId >= 0) {
    g.touchId = -1;
    g.buttons &= ~Qt::MouseButtons(Qt::LeftButton);
    sendMouse(QEvent::MouseButtonRelease, Qt::LeftButton);
  }
}

static const wl_touch_listener touchListener = {onTouchDown, onTouchUp, onTouchMotion,
                                                onTouchFrame, onTouchCancel};

static void onSeatCaps(void *, wl_seat *seat, uint32_t caps) {
  const bool v3 = wl_seat_get_version(seat) >= 3;
  // Devices can come and go (hotplug): create / release the wl_* objects to match.
  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !g.keyboard) {
    g.keyboard = wl_seat_get_keyboard(seat);
    wl_keyboard_add_listener(g.keyboard, &keyboardListener, nullptr);
  } else if (!(caps & WL_SEAT_CAPABILITY_KEYBOARD) && g.keyboard) {
    if (v3) wl_keyboard_release(g.keyboard); else wl_keyboard_destroy(g.keyboard);
    g.keyboard = nullptr;
    g.repeatDelayTimer->stop();
    g.repeatTimer->stop();
  }
  if ((caps & WL_SEAT_CAPABILITY_POINTER) && !g.pointer) {
    g.pointer = wl_seat_get_pointer(seat);
    wl_pointer_add_listener(g.pointer, &pointerListener, nullptr);
  } else if (!(caps & WL_SEAT_CAPABILITY_POINTER) && g.pointer) {
    if (v3) wl_pointer_release(g.pointer); else wl_pointer_destroy(g.pointer);
    g.pointer = nullptr;
    g.pointerOutput = nullptr;
  }
  if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !g.touch) {
    g.touch = wl_seat_get_touch(seat);
    wl_touch_add_listener(g.touch, &touchListener, nullptr);
  } else if (!(caps & WL_SEAT_CAPABILITY_TOUCH) && g.touch) {
    if (v3) wl_touch_release(g.touch); else wl_touch_destroy(g.touch);
    g.touch = nullptr;
    g.touchId = -1;
  }
}
static void onSeatName(void *, wl_seat *, const char *) {}
static const wl_seat_listener seatListener = {onSeatCaps, onSeatName};

// -------------------------------------------------
// Registry
// -------------------------------------------------
static void onGlobal(void *, wl_registry *reg, uint32_t name, const char *iface,
                     uint32_t ver) {
  const QByteArray i(iface);
  if (i == wl_compositor_interface.name) {
    g.compositor = static_cast<wl_compositor *>(
        wl_registry_bind(reg, name, &wl_compositor_interface, std::min(ver, 4u)));
  } else if (i == wl_shm_interface.name) {
    g.shm = static_cast<wl_shm *>(wl_registry_bind(reg, name, &wl_shm_interface, 1));
  } else if (i == wl_seat_interface.name) {
    g.seat = static_cast<wl_seat *>(
        wl_registry_bind(reg, name, &wl_seat_interface, std::min(ver, 5u)));
    wl_seat_add_listener(g.seat, &seatListener, nullptr);
  } else if (i == wl_output_interface.name) {
    auto *o = new Output;
    o->name = name;
    o->output = static_cast<wl_output *>(
        wl_registry_bind(reg, name, &wl_output_interface, std::min(ver, 3u)));
    g.outputs.push_back(o);
    if (g.lock) // hot-plugged after the lock was requested
      addLockSurface(o);
  } else if (i == ext_session_lock_manager_v1_interface.name) {
    g.manager = static_cast<ext_session_lock_manager_v1 *>(
        wl_registry_bind(reg, name, &ext_session_lock_manager_v1_interface, 1));
  }
}

static void onGlobalRemove(void *, wl_registry *, uint32_t name) {
  for (Output *o : g.outputs) {
    if (o->name == name) {
      removeOutput(o);
      ensurePrimary();
      return;
    }
  }
}

static const wl_registry_listener registryListener = {onGlobal, onGlobalRemove};

// -------------------------------------------------
// Wayland <-> Qt event loop glue
// -------------------------------------------------
static void pumpWayland() {
  while (wl_display_prepare_read(g.display) != 0)
    wl_display_dispatch_pending(g.display);
  wl_display_flush(g.display);
  if (wl_display_read_events(g.display) < 0 || wl_display_get_error(g.display) != 0) {
    qWarning() << "Wayland connection error";
    _exit(1); // compositor is gone, nothing left to unlock
  }
  wl_display_dispatch_pending(g.display);
  wl_display_flush(g.display);
}

void scheduleUnlock();

// -------------------------------------------------
// LOAD QML (unchanged, except for the authResult hook)
// -------------------------------------------------
void loadQml(QQmlApplicationEngine *eng, const QUrl &qmlUrl) {
  static LockManager lockManager;
  static bool authHooked = false;
  if (!authHooked) {
    authHooked = true;
    // Correct password (checked through PAM) -> release the session lock.
    QObject::connect(&lockManager, &LockManager::authResult,
                     [](bool success) {
                       if (success)
                         scheduleUnlock();
                     });
  }
  eng->rootContext()->setContextProperty("lockManager", &lockManager);

  QString userName = qgetenv("USER");
  if (userName.isEmpty())
    userName = qgetenv("USERNAME");
  eng->rootContext()->setContextProperty("systemUsername", userName);

  QString avatarPath =
      QString("/var/lib/AccountsService/icons/%1").arg(userName);

  QString avatarUrl = QFileInfo::exists(avatarPath)
                          ? QUrl::fromLocalFile(avatarPath).toString()
                          : "qrc:/images/default-avatar.png";

  eng->rootContext()->setContextProperty("userAvatar", avatarUrl);

  QString win8SettingsPath =
      QDir(QStandardPaths::writableLocation(QStandardPaths::ConfigLocation))
          .filePath("Win8Settings/settings.ini");

  QSettings win8Settings(win8SettingsPath, QSettings::IniFormat);

  QVariantMap Win8Colors;
  win8Settings.beginGroup("Colors");
  Win8Colors["background"] = win8Settings.value("Background", "#000000");
  Win8Colors["tile"] = win8Settings.value("Tile", "#ffffff");
  Win8Colors["tileHighlight"] = win8Settings.value("TileHighlight", "#ff0000");
  win8Settings.endGroup();

  eng->rootContext()->setContextProperty("Win8Colors",
                                         QVariant::fromValue(Win8Colors));

  win8Settings.beginGroup("Wallpaper");
  QString lockscreenPath = win8Settings.value("Lockscreen").toString();
  win8Settings.endGroup();

  QString lockscreenWallpaper =
      QFileInfo::exists(lockscreenPath)
          ? QUrl::fromLocalFile(lockscreenPath).toString()
          : "";

  eng->rootContext()->setContextProperty("wallpaperPath", lockscreenWallpaper);

  eng->load(qmlUrl);
}


// -------------------------------------------------
// Main
// -------------------------------------------------
int runLockscreen(int argc, char *argv[]) {
  // Qt is only used to run the QML scene: no Wayland platform plugin, and the
  // software scene graph so frames can be grabbed into shm buffers.
  qputenv("QT_QPA_PLATFORM", "offscreen");
  QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);

  QGuiApplication app(argc, argv);
  app.setQuitOnLastWindowClosed(false); // QML closes its window after login; we unlock explicitly
  QGuiApplication::setFont(QFont("Sans Serif")); // offscreen has no default font

  QSharedMemory sharedMemory("Win8LockSingleton");
  if (!sharedMemory.create(1)) {
    // A killed instance leaves its segment behind on Linux; attaching and
    // detaching frees it if nobody is really using it. Without this a crashed
    // locker would stop a new one from starting while the session is locked.
    if (sharedMemory.attach())
      sharedMemory.detach();
    if (!sharedMemory.create(1)) {
      qWarning() << "Another instance already running.";
      return 0;
    }
  }

  g.display = wl_display_connect(nullptr);
  if (!g.display) {
    qWarning() << "Cannot connect to Wayland display";
    return 1;
  }

  g.registry = wl_display_get_registry(g.display);
  wl_registry_add_listener(g.registry, &registryListener, nullptr);
  wl_display_roundtrip(g.display);
  wl_display_roundtrip(g.display); // seat capabilities, keymap

  if (!g.manager) {
    qWarning() << "Compositor does not support ext-session-lock-v1";
    return 1;
  }
  if (!g.compositor || !g.shm || g.outputs.empty()) {
    qWarning() << "Missing wl_compositor / wl_shm / wl_output";
    return 1;
  }

  g.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);

  // Mouse cursor (the compositor does not draw one for us)
  g.cursorTheme = wl_cursor_theme_load(nullptr, 24, g.shm);
  if (g.cursorTheme)
    g.cursor = wl_cursor_theme_get_cursor(g.cursorTheme, "left_ptr");
  if (g.cursor) {
    g.cursorSurface = wl_compositor_create_surface(g.compositor);
    wl_surface_attach(g.cursorSurface, wl_cursor_image_get_buffer(g.cursor->images[0]), 0, 0);
    wl_surface_commit(g.cursorSurface);
  }

  g.repeatDelayTimer = new QTimer(&app);
  g.repeatDelayTimer->setSingleShot(true);
  g.repeatTimer = new QTimer(&app);
  QObject::connect(g.repeatDelayTimer, &QTimer::timeout, [] {
    if (g.repeatRate > 0)
      g.repeatTimer->start(std::max(1, 1000 / g.repeatRate));
  });
  QObject::connect(g.repeatTimer, &QTimer::timeout,
                   [] { sendKey(g.repeatKey, true, true); });

  // Ask for the lock, then give every output a lock surface.
  g.lock = ext_session_lock_manager_v1_lock(g.manager);
  ext_session_lock_v1_add_listener(g.lock, &lockListener, nullptr);
  for (Output *o : g.outputs)
    addLockSurface(o);
  wl_display_flush(g.display);

  QSocketNotifier notifier(wl_display_get_fd(g.display), QSocketNotifier::Read);
  QObject::connect(&notifier, &QSocketNotifier::activated, [] { pumpWayland(); });

  // Push frames to the compositor (only when something changed, plus a slow
  // refresh as a safety net).
  QTimer frameTimer;
  int ticks = 0;
  QObject::connect(&frameTimer, &QTimer::timeout, [&ticks] {
    ++ticks;
    if (ticks >= 30) {
      ticks = 0;
      markAllDirty();
    }
    renderDirty(false);
  });
  frameTimer.start(33);

  const int rc = app.exec();

  // If we leave without unlocking, the session intentionally stays locked.
  return rc;
}

int main(int argc, char *argv[]) { return runLockscreen(argc, argv); }
