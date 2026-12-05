/* Copyright (C) 2002-2005 RealVNC Ltd.  All Rights Reserved.
 * Copyright 2011-2025 Pierre Ossman for Cendio AB
 * 
 * This is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 * 
 * This software is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 * 
 * You should have received a copy of the GNU General Public License
 * along with this software; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA  02111-1307,
 * USA.
 */

#ifdef HAVE_CONFIG_H
#include <config.h>
#endif

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <stdexcept>

#include <core/LogWriter.h>
#include <core/i18n.h>
#include <core/string.h>

#include <rfb/CMsgWriter.h>
#include <rfb/Cursor.h>
#include <rfb/KeysymStr.h>
#include <rfb/ledStates.h>

// FLTK can pull in the X11 headers on some systems
#ifndef XK_VoidSymbol
#define XK_LATIN1
#define XK_MISCELLANY
#define XK_XKB_KEYS
#include <rfb/keysymdef.h>
#endif

#ifndef NoSymbol
#define NoSymbol 0
#endif

#include "fltk/layout.h"
#include "fltk/util.h"
#include "Viewport.h"
#include "CConn.h"
#include "OptionsDialog.h"
#include "SendTextDialog.h"
#include "DesktopWindow.h"
#include "parameters.h"
#include "vncviewer.h"

#include <sstream>
#include <algorithm>
#include <rfb/KeysymStr.h>
#include <rfb/keysymdef.h>

#include "PlatformPixelBuffer.h"
#include "keysym2ucs.h"

#include <FL/fl_draw.H>
#include <FL/fl_ask.H>

#include <FL/Fl_Menu.H>
#include <FL/Fl_Menu_Button.H>
#include <FL/x.H>

#if defined(WIN32)
#include "KeyboardWin32.h"
#include <windows.h>
#include <vector>
#include <string>

static std::wstring utf8_to_wstring(const char* utf8)
{
  int len = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
  if (len <= 0) return L"";
  std::vector<wchar_t> buf(len);
  MultiByteToWideChar(CP_UTF8, 0, utf8, -1, buf.data(), len);
  return std::wstring(buf.data());
}
#elif defined(__APPLE__)
#include "KeyboardMacOS.h"
#else
#include "KeyboardX11.h"
#endif

#ifdef __APPLE__
#include "cocoa.h"
#endif

static core::LogWriter vlog("Viewport");

// Menu constants

enum { ID_DISCONNECT, ID_FULLSCREEN, ID_MINIMIZE, ID_RESIZE,
       ID_CTRL, ID_ALT, ID_CTRLALTDEL,
       ID_REFRESH, ID_OPTIONS, ID_INFO, ID_ABOUT,
       ID_SENDTEXT };

// Used for fake key presses from the menu
static const int FAKE_CTRL_KEY_CODE = 0x10001;
static const int FAKE_ALT_KEY_CODE = 0x10002;
static const int FAKE_DEL_KEY_CODE = 0x10003;

// Used for fake key presses for lock key sync
static const int FAKE_KEY_CODE = 0xffff;

// Used for fake key presses when sending text as keystrokes
static const int FAKE_STROKE_KEY_CODE = 0xfffe;
static const double STROKE_INTERVAL = 0.010;

Viewport::Viewport(int w, int h, CConn* cc_)
  : Fl_Widget(0, 0, w, h), cc(cc_), frameBuffer(nullptr),
    scale(1.0),
    lastPointerPos(0, 0), lastButtonMask(0),
    keyboard(nullptr), shortcutBypass(false), shortcutActive(false),
    firstLEDState(true), pendingClientClipboard(false),
    sendTextDialog(nullptr),
    menuCtrlKey(false), menuAltKey(false),
    strokeSending(false), strokePos(0),
    cursor(nullptr),
    cursorIsBlank(false),
    cursorForced(false),
    serverCursorWidth(0),
    serverCursorHeight(0)
{
#if defined(WIN32)
  keyboard = new KeyboardWin32(this);
#elif defined(__APPLE__)
  keyboard = new KeyboardMacOS(this);
#else
  keyboard = new KeyboardX11(this);
#endif

  Fl::add_clipboard_notify(handleClipboardChange, this);

  // We need to intercept keyboard events early
  Fl::add_system_handler(handleSystemEvent, this);

  // FIXME: We should only disable this whilst we have keyboard focus,
  //        but we also need to keep it disabled when we lose focus to
  //        any layout selector so it can properly filter out the
  //        layouts we don't support
  Fl::disable_im();

  frameBuffer = new PlatformPixelBuffer(w, h);
  assert(frameBuffer);
  cc->setFramebuffer(frameBuffer);

  contextMenu = new Fl_Menu_Button(0, 0, 0, 0);
  // Setting box type to FL_NO_BOX prevents it from trying to draw the
  // button component (which we don't want)
  contextMenu->box(FL_NO_BOX);

  // The (invisible) button associated with this widget can mess with
  // things like Fl_Scroll so we need to get rid of any parents.
  // Unfortunately that's not possible because of STR #2654, but
  // reparenting to the current window works for most cases.
  window()->add(contextMenu);

  unsigned modifierMask = 0;
  for (core::EnumListEntry key : shortcutModifiers)
    modifierMask |= ShortcutHandler::parseModifier(key.getValueStr().c_str());

  shortcutHandler.setModifiers(modifierMask);

  OptionsDialog::addCallback(handleOptions, this);

  // Make sure we have an initial blank cursor set
  setCursor();

  parseKeyMappings();
}


Viewport::~Viewport()
{
  // Unregister all timeouts in case they get a change tro trigger
  // again later when this object is already gone.
  stopTextStrokes();

  if (sendTextDialog) {
    sendTextDialog->hide();
    delete sendTextDialog;
  }

  Fl::remove_timeout(handlePointerTimeout, this);
  Fl::remove_timeout(popupContextMenuTimeout, this);

  Fl::remove_system_handler(handleSystemEvent);

  Fl::remove_clipboard_notify(handleClipboardChange);

  OptionsDialog::removeCallback(handleOptions);

  if (cursor) {
    if (!cursor->alloc_array)
      delete [] cursor->array;
    delete cursor;
  }

  delete keyboard;
  Fl::enable_im();

  // FLTK automatically deletes all child widgets, so we shouldn't touch
  // them ourselves here
}


const rfb::PixelFormat &Viewport::getPreferredPF()
{
  return frameBuffer->getPF();
}


int Viewport::framebufferWidth() const
{
  return frameBuffer->width();
}

int Viewport::framebufferHeight() const
{
  return frameBuffer->height();
}

void Viewport::resizeFramebuffer(int w, int h)
{
  if ((w != frameBuffer->width()) || (h != frameBuffer->height())) {
    vlog.debug("Resizing framebuffer from %dx%d to %dx%d",
               frameBuffer->width(), frameBuffer->height(), w, h);

    frameBuffer = new PlatformPixelBuffer(w, h);
    assert(frameBuffer);
    cc->setFramebuffer(frameBuffer);
  }

  // Keep the widget at the (scaled) visual size
  int sw, sh;

  sw = (int)((double)w * scale + 0.5);
  sh = (int)((double)h * scale + 0.5);

  if ((sw != this->w()) || (sh != this->h()))
    Fl_Widget::resize(x(), y(), sw, sh);
}

void Viewport::setScale(double s)
{
  if (s < 0.01)
    s = 0.01;
  if (s > 1.0)
    s = 1.0;
  if (s == scale)
    return;

  scale = s;

  int sw, sh;

  sw = (int)((double)frameBuffer->width() * scale + 0.5);
  sh = (int)((double)frameBuffer->height() * scale + 0.5);

  if ((sw != this->w()) || (sh != this->h()))
    Fl_Widget::resize(x(), y(), sw, sh);
}

core::Point Viewport::mapToFramebuffer(const core::Point& p) const
{
  if (scale >= 0.999)
    return p;

  return core::Point((int)((double)p.x / scale + 0.5),
                     (int)((double)p.y / scale + 0.5));
}


// Copy the areas of the framebuffer that have been changed (damaged)
// to the displayed window.

void Viewport::updateWindow()
{
  core::Rect r;

  r = frameBuffer->getDamage();

  // The damage is in native framebuffer coordinates; map it to the
  // on-screen viewport (which may be scaled) so the right pixels repaint.
  if (scale >= 0.999) {
    damage(FL_DAMAGE_USER1, r.tl.x + x(), r.tl.y + y(),
           r.width(), r.height());
  } else {
    int dx = (int)((double)r.tl.x * scale) + x();
    int dy = (int)((double)r.tl.y * scale) + y();
    int dw = (int)((double)r.width() * scale) + 2;
    int dh = (int)((double)r.height() * scale) + 2;
    damage(FL_DAMAGE_USER1, dx, dy, dw, dh);
  }
}

static const char * dotcursor_xpm[] = {
  "5 5 2 1",
  ".	c #000000",
  " 	c #FFFFFF",
  "     ",
  " ... ",
  " ... ",
  " ... ",
  "     "};

void Viewport::setCursor()
{
  int width, height;
  core::Point hotspot;
  const uint8_t* data;

  int i;

  if (cursor) {
    if (!cursor->alloc_array)
      delete [] cursor->array;
    delete cursor;
  }

  width = cc->server.cursor().width();
  height = cc->server.cursor().height();
  hotspot = cc->server.cursor().hotspot();
  data = cc->server.cursor().getBuffer();

  // A cursor the server merely repeats is not a new one, so a request
  // to force the pointer visible survives it
  if ((width != serverCursorWidth) || (height != serverCursorHeight) ||
      (hotspot.x != serverCursorHotspot.x) ||
      (hotspot.y != serverCursorHotspot.y) ||
      ((width*height > 0) &&
       (memcmp(data, serverCursorData.data(), width*height*4) != 0))) {
    cursorForced = false;
    serverCursorWidth = width;
    serverCursorHeight = height;
    serverCursorHotspot = hotspot;
    serverCursorData.assign(data, data + width*height*4);
  }

  for (i = 0; i < width*height; i++)
    if (data[i*4 + 3] != 0) break;

  cursorIsBlank = i == width*height;

  if (cursorIsBlank && alwaysCursor) {
    // This is the default in case the local cursor should be displayed yet cursorType is invalid.
    // Since the cursor variable isn't used if the cursorType is system, we can do this without checking the current
    // type which helps handle changing the type while the viewer is running.
    vlog.debug("Cursor is empty, using dot");

    Fl_Pixmap pxm(dotcursor_xpm);
    cursor = new Fl_RGB_Image(&pxm);
    cursorHotspot.x = cursorHotspot.y = 2;
  } else {
    if ((width == 0) || (height == 0)) {
      uint8_t *buffer = new uint8_t[4];
      memset(buffer, 0, 4);
      cursor = new Fl_RGB_Image(buffer, 1, 1, 4);
      cursorHotspot.x = cursorHotspot.y = 0;
    } else {
      uint8_t *buffer = new uint8_t[width * height * 4];
      memcpy(buffer, data, width * height * 4);
      cursor = new Fl_RGB_Image(buffer, width, height, 4);
      cursorHotspot = hotspot;
    }
  }

  // Apply the cursor as soon as we get an update, even if the mouse is
  // not over us: FLTK hands the cursor to the system right away. With
  // the old Fl::belowmouse() guard the first cursor of a session was
  // never applied, as Windows only reports the pointer as being over us
  // once the mouse has actually been moved.
  if (window()->shown())
    showCursor();
}

void Viewport::showCursor()
{
  if (viewOnly) {
    window()->cursor(FL_CURSOR_DEFAULT);
    return;
  }

  // The system cursor replaces a blank one when asked for, and the
  // server's cursor while the pointer has been forced visible
  if (cursorForced ||
      (cursorIsBlank && alwaysCursor && (cursorType == "system"))) {
    window()->cursor(FL_CURSOR_DEFAULT);
  } else {
    window()->cursor(cursor, cursorHotspot.x, cursorHotspot.y);
  }
}

void Viewport::forceShowCursor()
{
  cursorForced = true;

  // FLTK passes the cursor to the system straight away, so the pointer
  // changes without having to be moved
  showCursor();
}

bool Viewport::specialKeysPressed() const
{
  unsigned pressedMask = 0;

  for (uint32_t keySym : physicalPressedKeysyms)
    pressedMask |= ShortcutHandler::keySymToModifier(keySym);

  // More than one modifier (e.g. Ctrl+Alt) is never part of plain typing
  return (pressedMask & (pressedMask - 1)) != 0;
}

void Viewport::handleClipboardRequest()
{
  if (viewOnly)
    return;

  Fl::paste(*this, clipboardSource);
}

void Viewport::handleClipboardAnnounce(bool available)
{
  if (viewOnly)
    return;

  if (!acceptClipboard)
    return;

  if (!available) {
    vlog.debug("Clipboard is no longer available on server");
    return;
  }

  if (!hasFocus()) {
    vlog.debug("Got notification of new clipboard on server whilst not focused, ignoring");
    return;
  }

  pendingClientClipboard = false;

  vlog.debug("Got notification of new clipboard on server, requesting data");
  cc->requestClipboard();
}

void Viewport::handleClipboardData(const char* data)
{
  size_t len;

  if (!hasFocus())
    return;

  len = strlen(data);

  vlog.debug("Got clipboard data (%d bytes)", (int)len);

  // RFB doesn't have separate selection and clipboard concepts, so we
  // dump the data into both variants.
#if !defined(WIN32) && !defined(__APPLE__)
  if (setPrimary)
    Fl::copy(data, len, 0);
#endif
  Fl::copy(data, len, 1);
}

void Viewport::setLEDState(unsigned int ledState)
{
  vlog.debug("Got server LED state: 0x%08x", ledState);

  // The first message is just considered to be the server announcing
  // support for this extension. We will push our state to sync up the
  // server when we get focus. If we already have focus we need to push
  // it here though.
  if (firstLEDState) {
    firstLEDState = false;
    if (hasFocus())
      pushLEDState();
    return;
  }

  if (viewOnly)
    return;

  if (!hasFocus())
    return;

  keyboard->setLEDState(ledState);
}

void Viewport::pushLEDState()
{
  unsigned int ledState;

  if (viewOnly)
    return;

  // Server support?
  if (cc->server.ledState() == rfb::ledUnknown)
    return;

  ledState = keyboard->getLEDState();
  if (ledState == rfb::ledUnknown)
    return;

#if defined(__APPLE__)
  // No support for Scroll Lock //
  ledState |= (cc->server.ledState() & rfb::ledScrollLock);
#endif

  if ((ledState & rfb::ledCapsLock) !=
      (cc->server.ledState() & rfb::ledCapsLock)) {
    vlog.debug("Inserting fake CapsLock to get in sync with server");
    sendKeyPress(FAKE_KEY_CODE, 0x3a, XK_Caps_Lock);
    sendKeyRelease(FAKE_KEY_CODE);
  }
  if ((ledState & rfb::ledNumLock) !=
      (cc->server.ledState() & rfb::ledNumLock)) {
    vlog.debug("Inserting fake NumLock to get in sync with server");
    sendKeyPress(FAKE_KEY_CODE, 0x45, XK_Num_Lock);
    sendKeyRelease(FAKE_KEY_CODE);
  }
  if ((ledState & rfb::ledScrollLock) !=
      (cc->server.ledState() & rfb::ledScrollLock)) {
    vlog.debug("Inserting fake ScrollLock to get in sync with server");
    sendKeyPress(FAKE_KEY_CODE, 0x46, XK_Scroll_Lock);
    sendKeyRelease(FAKE_KEY_CODE);
  }
}


void Viewport::draw(Surface* dst)
{
  int X, Y, W, H;

  // Check what actually needs updating
  fl_clip_box(x(), y(), w(), h(), X, Y, W, H);
  if ((W == 0) || (H == 0))
    return;

  int local_x, local_y;

  local_x = X - x();
  local_y = Y - y();

  if (scale >= 0.999) {
    frameBuffer->draw(dst, local_x, local_y, X, Y, W, H);
  } else {
    int sx, sy, sw, sh;

    sx = (int)((double)local_x / scale);
    sy = (int)((double)local_y / scale);
    sw = (int)((double)W / scale) + 1;
    sh = (int)((double)H / scale) + 1;

    if (sx < 0)
      sx = 0;
    if (sy < 0)
      sy = 0;
    if (sx + sw > frameBuffer->width())
      sw = frameBuffer->width() - sx;
    if (sy + sh > frameBuffer->height())
      sh = frameBuffer->height() - sy;

    if ((sw > 0) && (sh > 0))
      frameBuffer->draw(dst, sx, sy, sw, sh, X, Y, W, H);
  }
}


void Viewport::draw()
{
  int X, Y, W, H;

  // Check what actually needs updating
  fl_clip_box(x(), y(), w(), h(), X, Y, W, H);
  if ((W == 0) || (H == 0))
    return;

  int local_x, local_y;

  local_x = X - x();
  local_y = Y - y();

  if (scale >= 0.999) {
    frameBuffer->draw(local_x, local_y, X, Y, W, H);
  } else {
    int sx, sy, sw, sh;

    sx = (int)((double)local_x / scale);
    sy = (int)((double)local_y / scale);
    sw = (int)((double)W / scale) + 1;
    sh = (int)((double)H / scale) + 1;

    if (sx < 0)
      sx = 0;
    if (sy < 0)
      sy = 0;
    if (sx + sw > frameBuffer->width())
      sw = frameBuffer->width() - sx;
    if (sy + sh > frameBuffer->height())
      sh = frameBuffer->height() - sy;

    if ((sw > 0) && (sh > 0))
      frameBuffer->draw(sx, sy, sw, sh, X, Y, W, H);
  }
}


void Viewport::resize(int x, int y, int w, int h)
{
  // The framebuffer is sized explicitly via resizeFramebuffer(); here we
  // only honour the (possibly scaled) widget geometry requested by the
  // parent window.
  Fl_Widget::resize(x, y, w, h);
}


int Viewport::handle(int event)
{
  std::string filtered;
  int buttonMask, wheelMask;

  switch (event) {
  case FL_PASTE:
    if (!core::isValidUTF8(Fl::event_text(), Fl::event_length())) {
      vlog.error(_("Invalid UTF-8 sequence in clipboard"));
      // Reset the state as if we don't have any clipboard data at all
      this->pendingClientClipboard = false;
      try {
        this->cc->announceClipboard(false);
      } catch (std::exception& e) {
        vlog.error("%s", e.what());
        abort_connection_with_unexpected_error(e);
      }
      return 1;
    }

    filtered = core::convertLF(Fl::event_text(), Fl::event_length());

    vlog.debug("Sending clipboard data (%d bytes)", (int)filtered.size());

    try {
      cc->sendClipboardData(filtered.c_str());
    } catch (std::exception& e) {
      vlog.error("%s", e.what());
      abort_connection_with_unexpected_error(e);
    }

    return 1;

  case FL_ENTER:
    showCursor();
    // Yes, we would like some pointer events please!
    return 1;

  case FL_LEAVE:
    window()->cursor(FL_CURSOR_DEFAULT);
    // We want a last move event to help trigger edge stuff
    handlePointerEvent(mapToFramebuffer({Fl::event_x() - x(),
                                         Fl::event_y() - y()}), 0);
    return 1;

  case FL_PUSH:
  case FL_RELEASE:
  case FL_DRAG:
  case FL_MOVE:
  case FL_MOUSEWHEEL:
    if ((event == FL_PUSH) || (event == FL_RELEASE) ||
        (event == FL_MOUSEWHEEL))
      stopTextStrokes();

    buttonMask = 0;
    if (Fl::event_button1())
      buttonMask |= 1 << 0;
    if (Fl::event_button2())
      buttonMask |= 1 << 1;
    if (Fl::event_button3())
      buttonMask |= 1 << 2;

  // The back/forward buttons are not supported by FTLK 1.3 and require
  // a patch which adds these buttons to the FLTK API. These buttons
  // will be part of the upcoming 1.4 API:
  //   * https://github.com/fltk/fltk/pull/1081
  //
  // A backport for branch-1.3 is available here:
  //   * https://github.com/fltk/fltk/pull/1083
#if defined(FL_BUTTON4) && defined(FL_BUTTON5)
    if (Fl::event_button4())
      buttonMask |= 1 << 7;
    if (Fl::event_button5())
      buttonMask |= 1 << 8;
#endif

    if (event == FL_MOUSEWHEEL) {
      wheelMask = 0;
      if (Fl::event_dy() < 0)
        wheelMask |= 1 << 3;
      if (Fl::event_dy() > 0)
        wheelMask |= 1 << 4;
      if (Fl::event_dx() < 0)
        wheelMask |= 1 << 5;
      if (Fl::event_dx() > 0)
        wheelMask |= 1 << 6;

      // A quick press of the wheel "button", followed by a immediate
      // release below
      handlePointerEvent(mapToFramebuffer({Fl::event_x() - x(),
                                           Fl::event_y() - y()}),
                         buttonMask | wheelMask);
    }

    handlePointerEvent(mapToFramebuffer({Fl::event_x() - x(),
                                         Fl::event_y() - y()}),
                       buttonMask);
    return 1;

  case FL_FOCUS:
    flushPendingClipboard();

    // We may have gotten our lock keys out of sync with the server
    // whilst we didn't have focus. Try to sort this out.
    pushLEDState();

    // Resend Ctrl/Alt if needed
    if (menuCtrlKey)
      sendKeyPress(FAKE_CTRL_KEY_CODE, 0x1d, XK_Control_L);
    if (menuAltKey)
      sendKeyPress(FAKE_ALT_KEY_CODE, 0x38, XK_Alt_L);

    // Yes, we would like some focus please!
    return 1;

  case FL_UNFOCUS:
    // We won't get more key events, so reset our knowledge about keys
    resetKeyboard();
    return 1;

  case FL_KEYDOWN:
  case FL_KEYUP:
    // Just ignore these as keys were handled in the event handler
    return 1;
  }

  return Fl_Widget::handle(event);
}

void Viewport::sendPointerEvent(const core::Point& pos,
                                uint16_t buttonMask)
{
  if (viewOnly)
      return;

  if ((pointerEventInterval == 0) || (buttonMask != lastButtonMask)) {
    try {
      cc->writer()->writePointerEvent(pos, buttonMask);
    } catch (std::exception& e) {
      vlog.error("%s", e.what());
      abort_connection_with_unexpected_error(e);
    }
  } else {
    if (!Fl::has_timeout(handlePointerTimeout, this))
      Fl::add_timeout((double)pointerEventInterval/1000.0,
                      handlePointerTimeout, this);
  }
  lastPointerPos = pos;
  lastButtonMask = buttonMask;
}

bool Viewport::hasFocus()
{
  Fl_Widget* focus;

  focus = Fl::grab();
  if (!focus)
    focus = Fl::focus();

  return focus == this;
}

void Viewport::handleClipboardChange(int source, void *data)
{
  Viewport *self = (Viewport *)data;

  assert(self);

  if (viewOnly)
    return;

  if (!sendClipboard)
    return;

#if !defined(WIN32) && !defined(__APPLE__)
  if (!sendPrimary && (source == 0))
    return;
#endif

  if (!Fl::clipboard_contains(Fl::clipboard_plain_text)) {
    vlog.debug("Got non-plain text in local clipboard, ignoring.");
    // Reset the state as if we don't have any clipboard data at all
    self->pendingClientClipboard = false;
    try {
      self->cc->announceClipboard(false);
    } catch (std::exception& e) {
      vlog.error("%s", e.what());
      abort_connection_with_unexpected_error(e);
    }
    return;
  }

  self->clipboardSource = source;

  if (!self->hasFocus()) {
    vlog.debug("Local clipboard changed whilst not focused, will notify server later");
    self->pendingClientClipboard = true;
    // Clear any older client clipboard from the server
    try {
      self->cc->announceClipboard(false);
    } catch (std::exception& e) {
      vlog.error("%s", e.what());
      abort_connection_with_unexpected_error(e);
    }
    return;
  }

  vlog.debug("Local clipboard changed, notifying server");
  try {
    self->cc->announceClipboard(true);
  } catch (std::exception& e) {
    vlog.error("%s", e.what());
    abort_connection_with_unexpected_error(e);
  }
}


void Viewport::flushPendingClipboard()
{
  if (pendingClientClipboard) {
    vlog.debug("Focus regained after local clipboard change, notifying server");
    try {
      cc->announceClipboard(true);
    } catch (std::exception& e) {
      vlog.error("%s", e.what());
      abort_connection_with_unexpected_error(e);
    }
  }

  pendingClientClipboard = false;
}


void Viewport::handlePointerEvent(const core::Point& pos,
                                  uint16_t buttonMask)
{
  filterPointerEvent(pos, buttonMask);
}


void Viewport::handlePointerTimeout(void *data)
{
  Viewport *self = (Viewport *)data;

  assert(self);

  try {
    self->cc->writer()->writePointerEvent(self->lastPointerPos,
                                          self->lastButtonMask);
  } catch (std::exception& e) {
    vlog.error("%s", e.what());
    abort_connection_with_unexpected_error(e);
  }
}


static bool isRepeatableKeySym(uint32_t keySym)
{
  switch (keySym) {
  // Modifiers
  case XK_Shift_L:
  case XK_Shift_R:
  case XK_Shift_Lock:
  case XK_Control_L:
  case XK_Control_R:
  case XK_Caps_Lock:
  case XK_Meta_L:
  case XK_Meta_R:
  case XK_Alt_L:
  case XK_Alt_R:
  case XK_Super_L:
  case XK_Super_R:
  case XK_Hyper_L:
  case XK_Hyper_R:
  case XK_Num_Lock:
  case XK_Scroll_Lock:
  case XK_Kana_Lock:
  case XK_ISO_Level2_Latch:
  case XK_ISO_Level3_Shift:
  case XK_ISO_Level3_Latch:
  case XK_ISO_Level5_Shift:
  case XK_ISO_Level5_Latch:
  case XK_ISO_Group_Latch:
  case XK_ISO_Group_Lock:
  case XK_Mode_switch:
    return false;
  default:
    return true;
  }
}

static uint32_t utf8Decode(const std::string& str, size_t& pos)
{
  uint32_t ucs;

  if (pos >= str.size())
    return 0xfffd;

  unsigned char c = str[pos];
  if (c < 0x80) {
    pos++;
    return c;
  } else if ((c & 0xe0) == 0xc0) {
    ucs = c & 0x1f;
    if (pos + 1 >= str.size() || (str[pos+1] & 0xc0) != 0x80) {
      pos++;
      return 0xfffd;
    }
    ucs = (ucs << 6) | (str[pos+1] & 0x3f);
    pos += 2;
  } else if ((c & 0xf0) == 0xe0) {
    ucs = c & 0x0f;
    if (pos + 2 >= str.size() || (str[pos+1] & 0xc0) != 0x80 ||
        (str[pos+2] & 0xc0) != 0x80) {
      pos++;
      return 0xfffd;
    }
    ucs = (ucs << 12) | ((str[pos+1] & 0x3f) << 6) | (str[pos+2] & 0x3f);
    pos += 3;
  } else if ((c & 0xf8) == 0xf0) {
    ucs = c & 0x07;
    if (pos + 3 >= str.size() || (str[pos+1] & 0xc0) != 0x80 ||
        (str[pos+2] & 0xc0) != 0x80 || (str[pos+3] & 0xc0) != 0x80) {
      pos++;
      return 0xfffd;
    }
    ucs = (ucs << 18) | ((str[pos+1] & 0x3f) << 12) |
          ((str[pos+2] & 0x3f) << 6) | (str[pos+3] & 0x3f);
    pos += 4;
  } else {
    pos++;
    return 0xfffd;
  }

  return ucs;
}

void Viewport::sendTextStrokes(const std::string& text)
{
  stopTextStrokes();

  if (text.empty())
    return;

  // Make sure no modifiers are latched on the host, and that our menu
  // toggles are consistent with that
  resetKeyboard();
  menuCtrlKey = false;
  menuAltKey = false;

  strokeQueue = text;
  strokePos = 0;
  strokeSending = true;

  vlog.debug("Sending %d bytes as keystrokes", (int)strokeQueue.size());

  Fl::add_timeout(STROKE_INTERVAL, sendTextStrokesTimeout, this);
}

void Viewport::sendTextStrokesTimeout(void *data)
{
  Viewport *self = (Viewport *)data;

  assert(self);

  if (!self->strokeSending)
    return;

  uint32_t ucs = utf8Decode(self->strokeQueue, self->strokePos);
  uint32_t ks;

  if (ucs == '\n')
    ks = XK_Return;
  else if (ucs == '\t')
    ks = XK_Tab;
  else
    ks = ucs2keysym(ucs);

  if (ks == NoSymbol)
    vlog.debug("Skipping character without keysym");
  else {
    self->sendKeyPress(FAKE_STROKE_KEY_CODE, 0, ks);
    self->sendKeyRelease(FAKE_STROKE_KEY_CODE);
  }

  if (self->strokePos >= self->strokeQueue.size())
    self->stopTextStrokes();
  else
    Fl::repeat_timeout(STROKE_INTERVAL, sendTextStrokesTimeout, data);
}

void Viewport::stopTextStrokes()
{
  if (!strokeSending)
    return;

  strokeSending = false;
  strokeQueue.clear();
  strokePos = 0;

  Fl::remove_timeout(sendTextStrokesTimeout, this);
}

void Viewport::showSendTextDialog()
{
  // Non-modal: the user can click into the VNC session to focus the
  // remote window before hitting "Send". Calling show() on an already
  // open dialog just raises it.
  if (!sendTextDialog)
    sendTextDialog = new SendTextDialog(sendTextFromDialog, this);

  sendTextDialog->show();
}

void Viewport::sendTextFromDialog(const std::string& text, void *data)
{
  Viewport *self = (Viewport *)data;

  if (!core::isValidUTF8(text.c_str(), text.size())) {
    fl_alert("%s", _("Invalid UTF-8 sequence in text input"));
    return;
  }

  self->sendTextStrokes(core::convertLF(text.c_str(), text.size()));
}

void Viewport::resetKeyboard()
{
  stopTextStrokes();

  try {
    cc->releaseAllKeys();
  } catch (std::exception& e) {
    vlog.error("%s", e.what());
    abort_connection_with_unexpected_error(e);
  }

  keyboard->reset();

  shortcutHandler.reset();
  shortcutBypass = false;
  shortcutActive = false;
  pressedKeys.clear();

  physicalPressedKeysyms.clear();
  physicalKeyToKeysym.clear();
  serverPressedKeysyms.clear();
  keysymToSentSystemKeyCode.clear();
  keysymToPhysicalEvent.clear();
  keyRepeatParity.clear();
  physicalKeyToSentKeys.clear();
}

static std::vector<std::string> splitString(const std::string& s, char delim) {
  std::vector<std::string> elems;
  std::stringstream ss(s);
  std::string item;
  while (std::getline(ss, item, delim)) {
    if (!item.empty())
      elems.push_back(item);
  }
  return elems;
}

static bool parseKeysymList(const std::string& s, std::vector<uint32_t>& outList) {
  std::vector<std::string> parts = splitString(s, '+');
  for (const std::string& part : parts) {
    size_t start = part.find_first_not_of(" \t\r\n");
    size_t end = part.find_last_not_of(" \t\r\n");
    if (start == std::string::npos)
      continue;
    std::string keyName = part.substr(start, end - start + 1);
    unsigned int ks = StringToKeysym(keyName.c_str());
    if (ks == 0) {
      if (keyName.length() == 1) {
        ks = (unsigned char)keyName[0];
      }
    }
    if (ks != 0) {
      outList.push_back(ks);
    } else {
      return false;
    }
  }
  return !outList.empty();
}

void Viewport::parseKeyMappings()
{
  keyMappingsList.clear();
  std::string mappingsStr = (const char*)keyMappings;
  if (mappingsStr.empty())
    return;

  std::vector<std::string> rules;
  std::string currentRule;
  for (char c : mappingsStr) {
    if (c == ';' || c == '\n' || c == '\r') {
      if (!currentRule.empty()) {
        rules.push_back(currentRule);
        currentRule.clear();
      }
    } else {
      currentRule.push_back(c);
    }
  }
  if (!currentRule.empty()) {
    rules.push_back(currentRule);
  }

  for (const std::string& rule : rules) {
    size_t arrowPos = rule.find("->");
    if (arrowPos == std::string::npos)
      continue;
    std::string srcStr = rule.substr(0, arrowPos);
    std::string destStr = rule.substr(arrowPos + 2);

    std::vector<uint32_t> srcList, destList;
    if (parseKeysymList(srcStr, srcList) && parseKeysymList(destStr, destList)) {
      KeyMapping km;
      for (uint32_t k : srcList) km.sourceKeys.insert(k);
      km.targetKeys = destList;
      keyMappingsList.push_back(km);
    }
  }

  // Sort mappings by sourceKeys.size() descending so that more specific chords match first!
  std::sort(keyMappingsList.begin(), keyMappingsList.end(),
            [](const KeyMapping& a, const KeyMapping& b) {
              return a.sourceKeys.size() > b.sourceKeys.size();
            });
}

void Viewport::updateKeyMappingState()
{
  std::set<uint32_t> matchedSourceKeys;
  std::set<uint32_t> desiredServerKeys;
  // Server keysym -> physical system key code it originates from (only
  // set when the origin is unambiguous, i.e. pass-through keys and
  // single-source mappings)
  std::map<uint32_t, int> repeatAttribution;

  for (const auto& mapping : keyMappingsList) {
    bool match = true;
    for (uint32_t sk : mapping.sourceKeys) {
      if (physicalPressedKeysyms.find(sk) == physicalPressedKeysyms.end() ||
          matchedSourceKeys.find(sk) != matchedSourceKeys.end()) {
        match = false;
        break;
      }
    }
    if (match) {
      for (uint32_t sk : mapping.sourceKeys) {
        matchedSourceKeys.insert(sk);
      }
      for (uint32_t tk : mapping.targetKeys) {
        desiredServerKeys.insert(tk);
      }
      if (mapping.sourceKeys.size() == 1) {
        uint32_t sk = *mapping.sourceKeys.begin();
        auto physIter = keysymToPhysicalEvent.find(sk);
        if (physIter != keysymToPhysicalEvent.end()) {
          for (uint32_t tk : mapping.targetKeys) {
            repeatAttribution[tk] = physIter->second.systemKeyCode;
          }
        }
      }
    }
  }

  for (uint32_t pk : physicalPressedKeysyms) {
    if (matchedSourceKeys.find(pk) == matchedSourceKeys.end()) {
      desiredServerKeys.insert(pk);
      auto physIter = keysymToPhysicalEvent.find(pk);
      if (physIter != keysymToPhysicalEvent.end())
        repeatAttribution[pk] = physIter->second.systemKeyCode;
    }
  }

  // Release keys no longer desired
  std::vector<uint32_t> keysToRelease;
  for (uint32_t sk : serverPressedKeysyms) {
    if (desiredServerKeys.find(sk) == desiredServerKeys.end()) {
      keysToRelease.push_back(sk);
    }
  }
  for (uint32_t rk : keysToRelease) {
    // Drop any client-side repeat attribution for this server keysym
    for (auto attrIter = physicalKeyToSentKeys.begin();
         attrIter != physicalKeyToSentKeys.end();) {
      attrIter->second.erase(rk);
      if (attrIter->second.empty())
        physicalKeyToSentKeys.erase(attrIter++);
      else
        ++attrIter;
    }

    auto sentIter = keysymToSentSystemKeyCode.find(rk);
    if (sentIter != keysymToSentSystemKeyCode.end()) {
      int systemKeyCode = sentIter->second;

      // Check if physical key and shortcutHandler handles release
      auto physIter = keysymToPhysicalEvent.find(rk);
      if (physIter != keysymToPhysicalEvent.end() && !shortcutBypass) {
        ShortcutHandler::KeyAction action = shortcutHandler.handleKeyRelease(systemKeyCode);
        if (action == ShortcutHandler::KeyIgnore || action == ShortcutHandler::KeyShortcut) {
          keysymToSentSystemKeyCode.erase(sentIter);
          serverPressedKeysyms.erase(rk);
          continue;
        }
        if (action == ShortcutHandler::KeyUnarm) {
          try {
            cc->releaseAllKeys();
          } catch (std::exception& e) {
            vlog.error("%s", e.what());
          }
          DesktopWindow *win = dynamic_cast<DesktopWindow*>(window());
          assert(win);
          win->ungrabKeyboard();
          keysymToSentSystemKeyCode.erase(sentIter);
          serverPressedKeysyms.erase(rk);
          continue;
        }
      }

      sendKeyRelease(systemKeyCode);
      keysymToSentSystemKeyCode.erase(sentIter);
      serverPressedKeysyms.erase(rk);
    }
  }

  // Press newly desired keys
  for (uint32_t dk : desiredServerKeys) {
    if (serverPressedKeysyms.find(dk) == serverPressedKeysyms.end()) {
      auto physIter = keysymToPhysicalEvent.find(dk);
      if (physIter != keysymToPhysicalEvent.end()) {
        int systemKeyCode = physIter->second.systemKeyCode;
        uint32_t keyCode = physIter->second.keyCode;

        // Check local shortcut
        if (!shortcutBypass) {
          ShortcutHandler::KeyAction action = shortcutHandler.handleKeyPress(systemKeyCode, dk);
          if (action == ShortcutHandler::KeyIgnore) {
            continue;
          }
          if (action == ShortcutHandler::KeyShortcut) {
            std::list<uint32_t> keySyms = keyboard->translateToKeySyms(systemKeyCode);
            uint32_t localSym = NoSymbol;
            for (auto iter = keySyms.begin(); iter != keySyms.end(); iter++) {
              bool found;
              switch (*iter) {
                case XK_space:
                case XK_G:
                case XK_g:
                case XK_M:
                case XK_m:
                case XK_KP_Enter:
                case XK_Return:
                  localSym = *iter;
                  found = true;
                  break;
                default:
                  found = false;
                  break;
              }
              if (found) break;
            }
            if (localSym == XK_space) {
              if (!shortcutActive) {
                shortcutBypass = true;
                shortcutHandler.reset();
              }
              continue;
            }
            shortcutActive = true;
            try {
              cc->releaseAllKeys();
            } catch (std::exception& e) {
              vlog.error("%s", e.what());
            }
            switch (localSym) {
              case XK_G:
              case XK_g:
                ((DesktopWindow*)window())->grabKeyboard();
                break;
              case XK_M:
              case XK_m:
                // Defer so the popup runs outside the keyboard event
                // dispatch (otherwise the modal menu misbehaves).
                Fl::add_timeout(0, popupContextMenuTimeout, this);
                break;
              case XK_KP_Enter:
              case XK_Return:
                if (window()->fullscreen_active()) {
                  fullScreen.setParam(false);
                  window()->fullscreen_off();
                } else {
                  fullScreen.setParam(true);
                  ((DesktopWindow*)window())->fullscreen_on();
                }
                break;
            }
            continue;
          }
        }
        sendKeyPress(systemKeyCode, keyCode, dk);
        serverPressedKeysyms.insert(dk);
        keysymToSentSystemKeyCode[dk] = systemKeyCode;
        auto attrIter = repeatAttribution.find(dk);
        if (attrIter != repeatAttribution.end())
          physicalKeyToSentKeys[attrIter->second][dk] = systemKeyCode;
      } else {
        int systemKeyCode = 0x10000 + dk;
        sendKeyPress(systemKeyCode, 0, dk);
        serverPressedKeysyms.insert(dk);
        keysymToSentSystemKeyCode[dk] = systemKeyCode;
        auto attrIter = repeatAttribution.find(dk);
        if (attrIter != repeatAttribution.end())
          physicalKeyToSentKeys[attrIter->second][dk] = systemKeyCode;
      }
    }
  }
}

void Viewport::handleKeyPress(int systemKeyCode,
                              uint32_t keyCode, uint32_t keySym)
{
  stopTextStrokes();

  // System-generated key repeat (the key is already pressed). Forward
  // every other repeat to the host so that its effective repeat rate is
  // half of the local (e.g. Windows) one.
  if (pressedKeys.count(systemKeyCode)) {
    if (isRepeatableKeySym(keySym)) {
      bool& parity = keyRepeatParity[systemKeyCode];
      parity = !parity;
      if (parity)
        sendKeyRepeat(systemKeyCode);
    }
    return;
  }

  pressedKeys.insert(systemKeyCode);

  physicalPressedKeysyms.insert(keySym);
  physicalKeyToKeysym[systemKeyCode] = keySym;
  keysymToPhysicalEvent[keySym] = {systemKeyCode, keyCode};

  updateKeyMappingState();

  // Special keys are an explicit request for the viewer's attention, so
  // make sure the pointer can be seen
  if (revealCursor && specialKeysPressed())
    forceShowCursor();
}

void Viewport::sendKeyPress(int systemKeyCode,
                            uint32_t keyCode, uint32_t keySym)
{
  if (viewOnly)
    return;

  try {
    cc->sendKeyPress(systemKeyCode, keyCode, keySym);
  } catch (std::exception& e) {
    vlog.error("%s", e.what());
    abort_connection_with_unexpected_error(e);
  }
}

void Viewport::handleKeyRelease(int systemKeyCode)
{
  pressedKeys.erase(systemKeyCode);

  keyRepeatParity.erase(systemKeyCode);
  physicalKeyToSentKeys.erase(systemKeyCode);

  if (pressedKeys.empty())
    shortcutActive = false;

  auto iter = physicalKeyToKeysym.find(systemKeyCode);
  if (iter != physicalKeyToKeysym.end()) {
    uint32_t keySym = iter->second;
    physicalPressedKeysyms.erase(keySym);
    physicalKeyToKeysym.erase(iter);

    updateKeyMappingState();

    keysymToPhysicalEvent.erase(keySym);
  }

  if (pressedKeys.empty())
    shortcutBypass = false;
}

void Viewport::sendKeyRelease(int systemKeyCode)
{
  if (viewOnly)
    return;

  try {
    cc->sendKeyRelease(systemKeyCode);
  } catch (std::exception& e) {
    vlog.error("%s", e.what());
    abort_connection_with_unexpected_error(e);
  }
}

void Viewport::sendKeyRepeat(int systemKeyCode)
{
  auto attrIter = physicalKeyToSentKeys.find(systemKeyCode);
  if (attrIter == physicalKeyToSentKeys.end())
    return;

  // The host considers these keys already pressed, so a repeat has to be
  // a full release/press cycle with the same keysym
  for (const auto& kv : attrIter->second) {
    uint32_t keySym = kv.first;
    int sentCode = kv.second;

    uint32_t keyCode = 0;
    auto physIter = keysymToPhysicalEvent.find(keySym);
    if (physIter != keysymToPhysicalEvent.end())
      keyCode = physIter->second.keyCode;

    sendKeyRelease(sentCode);
    sendKeyPress(sentCode, keyCode, keySym);
  }
}


int Viewport::handleSystemEvent(void *event, void *data)
{
  Viewport *self = (Viewport *)data;
  bool consumed;

  assert(self);

  if (!self->hasFocus())
    return 0;

  // Special event that means we temporarily lost some input
  if (self->keyboard->isKeyboardReset(event)) {
    self->resetKeyboard();
    return 1;
  }

  consumed = self->keyboard->handleEvent(event);
  if (consumed)
    return 1;

  return 0;
}

// FIXME: gcc confuses ID_DISCONNECT with NULL
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wzero-as-null-pointer-constant"
void Viewport::initContextMenu()
{
  contextMenu->clear();

  fltk_menu_add(contextMenu, C_("ContextMenu|", "Disconn&ect"),
                0, nullptr, (void*)ID_DISCONNECT, FL_MENU_DIVIDER);

  fltk_menu_add(contextMenu, C_("ContextMenu|", "&Full screen"),
                0, nullptr, (void*)ID_FULLSCREEN,
                FL_MENU_TOGGLE | (window()->fullscreen_active()?FL_MENU_VALUE:0));
  fltk_menu_add(contextMenu, C_("ContextMenu|", "Minimi&ze"),
                0, nullptr, (void*)ID_MINIMIZE, 0);
  fltk_menu_add(contextMenu, C_("ContextMenu|", "Resize &window to session"),
                0, nullptr, (void*)ID_RESIZE,
                (window()->fullscreen_active()?FL_MENU_INACTIVE:0) |
                FL_MENU_DIVIDER);

  fltk_menu_add(contextMenu, C_("ContextMenu|", "&Ctrl"),
                0, nullptr, (void*)ID_CTRL,
                FL_MENU_TOGGLE | (menuCtrlKey?FL_MENU_VALUE:0));
  fltk_menu_add(contextMenu, C_("ContextMenu|", "&Alt"),
                0, nullptr, (void*)ID_ALT,
                FL_MENU_TOGGLE | (menuAltKey?FL_MENU_VALUE:0));

  fltk_menu_add(contextMenu, C_("ContextMenu|", "Send Ctrl-Alt-&Del"),
                0, nullptr, (void*)ID_CTRLALTDEL, 0);

  fltk_menu_add(contextMenu, C_("ContextMenu|", "Send &text"),
                0, nullptr, (void*)ID_SENDTEXT,
                (viewOnly ? FL_MENU_INACTIVE : 0) | FL_MENU_DIVIDER);

  fltk_menu_add(contextMenu, C_("ContextMenu|", "&Refresh screen"),
                0, nullptr, (void*)ID_REFRESH, FL_MENU_DIVIDER);

  fltk_menu_add(contextMenu, C_("ContextMenu|", "&Options..."),
                0, nullptr, (void*)ID_OPTIONS, 0);
  fltk_menu_add(contextMenu, C_("ContextMenu|", "Connection &info..."),
                0, nullptr, (void*)ID_INFO, 0);
  fltk_menu_add(contextMenu, C_("ContextMenu|", "About &TigerVNC..."),
                0, nullptr, (void*)ID_ABOUT, 0);
}
#pragma GCC diagnostic pop

void Viewport::popupContextMenuTimeout(void *data)
{
  Viewport *self = (Viewport *)data;

  Fl::remove_timeout(popupContextMenuTimeout, self);

  self->popupContextMenu();
}

void Viewport::popupContextMenu()
{
  const Fl_Menu_Item *m;

  // Make sure the menu is reset to its initial state between goes or
  // it will start up highlighting the previously selected entry.
  contextMenu->value(-1);

  // initialize context menu before display
  initContextMenu();

  // Unfortunately FLTK doesn't reliably restore the mouse pointer for
  // menus, so we have to help it out.
  if (Fl::belowmouse() == this)
    window()->cursor(FL_CURSOR_DEFAULT);

  // FLTK also doesn't switch focus properly for menus
  Fl::handle(FL_UNFOCUS, window());

  // When invoked from the keyboard shortcut the event coordinates may be
  // stale or outside the window, so place the menu at the window centre
  // to make sure it is always visible.
  int mx, my;
  mx = window()->x() + window()->w()/2;
  my = window()->y() + window()->h()/2;

  m = contextMenu->menu()->popup(mx, my);

  Fl::handle(FL_FOCUS, window());

  // Back to our proper mouse pointer.
  if (Fl::belowmouse() == this)
    showCursor();

  if (m == nullptr)
    return;

  bool toggleValue = false;
  if (m->argument() == ID_CTRL || m->argument() == ID_ALT) {
    toggleValue = m->value();
  }
  executeMenuAction(m->argument(), toggleValue);
}

void Viewport::executeMenuAction(int id, bool toggleValue)
{
  switch (id) {
  case ID_DISCONNECT:
    disconnect();
    break;
  case ID_FULLSCREEN:
    if (window()->fullscreen_active())
      window()->fullscreen_off();
    else
      ((DesktopWindow*)window())->fullscreen_on();
    break;
  case ID_MINIMIZE:
#ifdef __APPLE__
    // FIXME: Workaround for not being able to minimize in fullscreen
    // https://github.com/TigerVNC/tigervnc/pull/1813
    if (window()->fullscreen_active())
      window()->fullscreen_off();
#endif
    window()->iconize();
    break;
  case ID_RESIZE:
    if (window()->fullscreen_active())
      break;
    window()->size(w(), h());
    break;
  case ID_CTRL:
    if (toggleValue)
      sendKeyPress(FAKE_CTRL_KEY_CODE, 0x1d, XK_Control_L);
    else
      sendKeyRelease(FAKE_CTRL_KEY_CODE);
    menuCtrlKey = !menuCtrlKey;
    break;
  case ID_ALT:
    if (toggleValue)
      sendKeyPress(FAKE_ALT_KEY_CODE, 0x38, XK_Alt_L);
    else
      sendKeyRelease(FAKE_ALT_KEY_CODE);
    menuAltKey = !menuAltKey;
    break;
  case ID_CTRLALTDEL:
    sendKeyPress(FAKE_CTRL_KEY_CODE, 0x1d, XK_Control_L);
    sendKeyPress(FAKE_ALT_KEY_CODE, 0x38, XK_Alt_L);
    sendKeyPress(FAKE_DEL_KEY_CODE, 0xd3, XK_Delete);

    sendKeyRelease(FAKE_DEL_KEY_CODE);
    sendKeyRelease(FAKE_ALT_KEY_CODE);
    sendKeyRelease(FAKE_CTRL_KEY_CODE);
    break;
  case ID_SENDTEXT:
    if (viewOnly)
      break;
    // Ongoing strokes must stop or they would keep typing whilst the
    // dialog has the focus
    stopTextStrokes();
    showSendTextDialog();
    break;
  case ID_REFRESH:
    cc->refreshFramebuffer();
    break;
  case ID_OPTIONS:
    OptionsDialog::showDialog();
    break;
  case ID_INFO:
    fl_message_title(_("VNC connection info"));
    fl_message("%s", fltk_escape(cc->connectionInfo().c_str()).c_str());
    break;
  case ID_ABOUT:
    about_vncviewer();
    break;
  }
}

#ifdef WIN32
void Viewport::popupNativeContextMenu()
{
  HMENU hMenu = CreatePopupMenu();
  if (!hMenu) return;

  AppendMenuW(hMenu, MF_STRING, ID_DISCONNECT, utf8_to_wstring(C_("ContextMenu|", "Disconn&ect")).c_str());
  AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
  
  UINT fsFlags = MF_STRING;
  if (window()->fullscreen_active()) fsFlags |= MF_CHECKED;
  AppendMenuW(hMenu, fsFlags, ID_FULLSCREEN, utf8_to_wstring(C_("ContextMenu|", "&Full screen")).c_str());
  
  AppendMenuW(hMenu, MF_STRING, ID_MINIMIZE, utf8_to_wstring(C_("ContextMenu|", "Minimi&ze")).c_str());
  
  UINT rsFlags = MF_STRING;
  if (window()->fullscreen_active()) rsFlags |= MF_GRAYED;
  AppendMenuW(hMenu, rsFlags, ID_RESIZE, utf8_to_wstring(C_("ContextMenu|", "Resize &window to session")).c_str());
  AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
  
  UINT ctrlFlags = MF_STRING;
  if (menuCtrlKey) ctrlFlags |= MF_CHECKED;
  AppendMenuW(hMenu, ctrlFlags, ID_CTRL, utf8_to_wstring(C_("ContextMenu|", "&Ctrl")).c_str());
  
  UINT altFlags = MF_STRING;
  if (menuAltKey) altFlags |= MF_CHECKED;
  AppendMenuW(hMenu, altFlags, ID_ALT, utf8_to_wstring(C_("ContextMenu|", "&Alt")).c_str());
  
  AppendMenuW(hMenu, MF_STRING, ID_CTRLALTDEL, utf8_to_wstring(C_("ContextMenu|", "Send Ctrl-Alt-&Del")).c_str());

  UINT scFlags = MF_STRING;
  if (viewOnly) scFlags |= MF_GRAYED;
  AppendMenuW(hMenu, scFlags, ID_SENDTEXT,
              utf8_to_wstring(C_("ContextMenu|", "Send &text")).c_str());
  AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
  
  AppendMenuW(hMenu, MF_STRING, ID_REFRESH, utf8_to_wstring(C_("ContextMenu|", "&Refresh screen")).c_str());
  AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
  
  AppendMenuW(hMenu, MF_STRING, ID_OPTIONS, utf8_to_wstring(C_("ContextMenu|", "&Options...")).c_str());
  AppendMenuW(hMenu, MF_STRING, ID_INFO, utf8_to_wstring(C_("ContextMenu|", "Connection &info...")).c_str());
  AppendMenuW(hMenu, MF_STRING, ID_ABOUT, utf8_to_wstring(C_("ContextMenu|", "About &TigerVNC...")).c_str());

  POINT pos;
  GetCursorPos(&pos);

  HWND hwnd = fl_xid(window());
  SetForegroundWindow(hwnd);
  UINT selectedId = TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                                   pos.x, pos.y, 0, hwnd, NULL);
  PostMessageW(hwnd, WM_NULL, 0, 0);
  DestroyMenu(hMenu);

  if (selectedId == 0) return;

  bool toggleValue = false;
  if (selectedId == ID_CTRL) {
    toggleValue = !menuCtrlKey;
  } else if (selectedId == ID_ALT) {
    toggleValue = !menuAltKey;
  }

  executeMenuAction(selectedId, toggleValue);
}
#endif

void Viewport::handleOptions(void *data)
{
  Viewport *self = (Viewport*)data;
  unsigned modifierMask;

  modifierMask = 0;
  for (core::EnumListEntry key : shortcutModifiers)
    modifierMask |= ShortcutHandler::parseModifier(key.getValueStr().c_str());

  self->shortcutHandler.setModifiers(modifierMask);

  if (!revealCursor)
    self->cursorForced = false;

  if (Fl::belowmouse() == self)
    self->showCursor();

  self->parseKeyMappings();
  self->updateKeyMappingState();
}
