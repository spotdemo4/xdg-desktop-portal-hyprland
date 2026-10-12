#pragma once

#include <libei-1.0/libeis.h>
#include <string>
#include "wlr-virtual-pointer-unstable-v1.hpp"
#include "virtual-keyboard-unstable-v1.hpp"
#include <memory>
#include "../includes.hpp"
#include "KeyboardState.hpp"

namespace Hyprutils::EventLoop {
    class IFDSource;
}

struct Keymap {
    int32_t  fd   = -1;
    uint32_t size = 0;
};

/*
 * Responsible to creating a socket for input communication
 */
class EmulatedInputServer {
  public:
    EmulatedInputServer(std::string socketPath);
    std::string socketPath;

    void        startEmulating(int activationId);
    void        stopEmulating();

    void        setKeymap(Keymap _keymap);
    void        resetPointer();

    void        sendMotion(double x, double y);
    void        sendKey(uint32_t key, bool pressed);
    void        sendModifiers(uint32_t modsDepressed, uint32_t modsLatched, uint32_t modsLocked, uint32_t group);
    void        sendButton(uint32_t button, bool pressed);
    void        sendScrollDelta(double x, double y);
    void        sendScrollDiscrete(int32_t x, int32_t y);
    void        sendScrollStop(bool stopX, bool stopY);
    void        sendPointerFrame();

    int         getFileDescriptor();

    void        setVirtualPointer(SP<CCZwlrVirtualPointerV1> ptr) {virtualPointer  = ptr;}
    void        setVirtualKeyboard(SP<CCZwpVirtualKeyboardV1> kb) {virtualKeyboard = kb; }

    void        stopServer();

  private:
    bool stop   = false;
    eis* eisCtx = nullptr;

    SP<Hyprutils::EventLoop::IFDSource> eisSource;

    struct Client {
        eis_client* handle = nullptr;
        eis_seat*   seat   = nullptr;

        eis_device* pointer  = nullptr;
        eis_device* keyboard = nullptr;
    } client;

    SP<CCZwlrVirtualPointerV1> virtualPointer  = nullptr;
    SP<CCZwpVirtualKeyboardV1> virtualKeyboard = nullptr;

    KeyboardState keyboardState;

    Keymap keymap;

    int    onEvent(eis_event* e);
    void   pollEvents();
    void   ensurePointer();
    void   ensureKeyboard();
    Keymap openKeymap();
    void   clearPointer();
    void   clearKeyboard();
    void   sendVirtualModifiers();

    struct SLayoutBox {
        double x = 0, y = 0, width = 1, height = 1;
    };
    // the box around every output, which absolute pointer motion spans
    static SLayoutBox layoutBox();
    void   releaseVirtualKeys();
};
