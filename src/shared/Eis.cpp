#include "Eis.hpp"
#include "../core/PortalManager.hpp"
#include "../helpers/MiscFunctions.hpp"
#include "../helpers/Log.hpp"
#include <algorithm>
#include <alloca.h>
#include <cmath>
#include <fcntl.h>
#include <hyprutils/eventLoop/EventLoop.hpp>
#include <hyprutils/os/FileDescriptor.hpp>
#include <libeis.h>
#include <sys/mman.h>
#include <unistd.h>
#include <linux/input-event-codes.h>

EmulatedInputServer::EmulatedInputServer(std::string socketName) {
    Debug::log(LOG, "[EIS] Init socket: {}", socketName);

    const char* xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg)
        socketPath = std::string(xdg) + "/" + socketName;

    if (socketPath.empty()) {
        Debug::log(ERR, "[EIS] Socket path is empty");
        return;
    }

    eisCtx = eis_new(nullptr);

    if (eis_setup_backend_socket(eisCtx, socketPath.c_str())) {
        Debug::log(ERR, "[EIS] Cannot init eis socket on {}", socketPath);
        return;
    }
    Debug::log(LOG, "[EIS] Listening on {}", socketPath);

    // libeis keeps owning its fd, the event loop owns a duplicate
    Hyprutils::OS::CFileDescriptor fd{fcntl(eis_get_fd(eisCtx), F_DUPFD_CLOEXEC, 0)};
    auto source = g_pPortalManager->eventLoop()->addFD(std::move(fd), Hyprutils::EventLoop::eEventMask::READABLE,
                                                       [this](Hyprutils::EventLoop::IFDSource&, Hyprutils::EventLoop::FdEventMask) { pollEvents(); });
    if (!source) {
        Debug::log(ERR, "[EIS] Cannot watch the eis socket: {}", source.error());
        return;
    }

    eisSource = *source;
}

void EmulatedInputServer::pollEvents() {
    eis_dispatch(eisCtx);

    //Pull every available events
    while (true) {
        eis_event* e = eis_get_event(eisCtx);

        if (!e) {
            eis_event_unref(e);
            break;
        }

        int rc = onEvent(e);
        eis_event_unref(e);
        if (rc != 0)
            break;
    }
}

int EmulatedInputServer::onEvent(eis_event* e) {
    eis_client* eisClient = nullptr;
    eis_seat*   seat      = nullptr;
    eis_device* device    = nullptr;

    switch (eis_event_get_type(e)) {
        case EIS_EVENT_CLIENT_CONNECT:
            eisClient = eis_event_get_client(e);
            Debug::log(LOG, "[EIS] {} client connected: {}", eis_client_is_sender(eisClient) ? "Sender" : "Receiver", eis_client_get_name(eisClient));

            if (client.handle) {
                Debug::log(WARN, "[EIS] Unexpected additional client {} connected to input capture session", eis_client_get_name(eisClient));
                eis_client_disconnect(eisClient);
                return 0;
            }

            client.handle = eisClient;

            eis_client_connect(eisClient);
            Debug::log(LOG, "[EIS] Creating new default seat");
            seat = eis_client_new_seat(eisClient, "default");

            eis_seat_configure_capability(seat, EIS_DEVICE_CAP_POINTER);
            eis_seat_configure_capability(seat, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
            eis_seat_configure_capability(seat, EIS_DEVICE_CAP_BUTTON);
            eis_seat_configure_capability(seat, EIS_DEVICE_CAP_SCROLL);
            eis_seat_configure_capability(seat, EIS_DEVICE_CAP_KEYBOARD);
            eis_seat_add(seat);
            client.seat = seat;
            break;
        case EIS_EVENT_CLIENT_DISCONNECT:
            eisClient = eis_event_get_client(e);
            Debug::log(LOG, "[EIS] {} disconnected", eis_client_get_name(eisClient));
            eis_client_disconnect(eisClient);

            eis_seat_unref(client.seat);
            clearPointer();
            clearKeyboard();
            client.handle = nullptr;
            break;
        case EIS_EVENT_SEAT_BIND:
            Debug::log(LOG, "[EIS] Binding seats...");

            if (eis_event_seat_has_capability(e, EIS_DEVICE_CAP_POINTER) && eis_event_seat_has_capability(e, EIS_DEVICE_CAP_BUTTON) &&
                eis_event_seat_has_capability(e, EIS_DEVICE_CAP_SCROLL))
                ensurePointer();
            else
                clearPointer();

            if (eis_event_seat_has_capability(e, EIS_DEVICE_CAP_KEYBOARD))
                ensureKeyboard();
            else
                clearKeyboard();
            break;
        case EIS_EVENT_DEVICE_CLOSED:
            device = eis_event_get_device(e);
            if (device == client.pointer)
                clearPointer();
            else if (device == client.keyboard) {
                Debug::log(LOG, "[EIS] Clearing keyboard");
                clearKeyboard();
            } else
                Debug::log(WARN, "[EIS] Unknown device to close");
            break;
        case EIS_EVENT_DEVICE_START_EMULATING:
            device = eis_event_get_device(e);
            Debug::log(LOG, "[EIS] Device {} is ready to send events", eis_device_get_name(device));
            break;
        case EIS_EVENT_DEVICE_STOP_EMULATING:
            device = eis_event_get_device(e);
            Debug::log(LOG, "[EIS] Device {} will no longer send events", eis_device_get_name(device));

            // Pointer idle/leave events must not reset the keyboard state.
            if (device == client.keyboard)
                releaseVirtualKeys();
            break;
        case EIS_EVENT_KEYBOARD_KEY:
            if (!virtualKeyboard) break;
            {
                const uint32_t keycode = eis_event_keyboard_get_key(e);
                const bool pressed = eis_event_keyboard_get_key_is_press(e);
                keyboardState.key(keycode, pressed);
                virtualKeyboard->sendKey(monotonicMs(), keycode, pressed);
                sendVirtualModifiers();
            }
            break;
        case EIS_EVENT_FRAME:
            if (!virtualPointer) break;
            virtualPointer->sendFrame();
            break;
        case EIS_EVENT_POINTER_MOTION:
            if (!virtualPointer) break;
            virtualPointer->sendMotion(monotonicMs(), wl_fixed_from_double(eis_event_pointer_get_dx(e)), wl_fixed_from_double(eis_event_pointer_get_dy(e)));
            break;
        case EIS_EVENT_POINTER_MOTION_ABSOLUTE:
            if (!virtualPointer) break;
            {
                // positions are in the layout's logical coordinates, which a pointer bound
                // to no output spans
                const auto LAYOUT = layoutBox();
                const auto X      = std::clamp(eis_event_pointer_get_absolute_x(e) - LAYOUT.x, 0.0, LAYOUT.width - 1.0);
                const auto Y      = std::clamp(eis_event_pointer_get_absolute_y(e) - LAYOUT.y, 0.0, LAYOUT.height - 1.0);
                virtualPointer->sendMotionAbsolute(monotonicMs(), static_cast<uint32_t>(X), static_cast<uint32_t>(Y), static_cast<uint32_t>(LAYOUT.width),
                                                   static_cast<uint32_t>(LAYOUT.height));
            }
            break;
        case EIS_EVENT_BUTTON_BUTTON:
            if (!virtualPointer) break;
            virtualPointer->sendButton(monotonicMs(), eis_event_button_get_button(e), eis_event_button_get_is_press(e));
            break;
        case EIS_EVENT_SCROLL_DELTA:
            if (!virtualPointer) break;
            virtualPointer->sendAxisSource(WL_POINTER_AXIS_SOURCE_FINGER);
            virtualPointer->sendAxis(monotonicMs(), WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(eis_event_scroll_get_dy(e)));
            virtualPointer->sendAxis(monotonicMs(), WL_POINTER_AXIS_HORIZONTAL_SCROLL, wl_fixed_from_double(eis_event_scroll_get_dx(e)));
            break;
        case EIS_EVENT_SCROLL_STOP:
            if (!virtualPointer) break;
            if (eis_event_scroll_get_stop_x(e))
                virtualPointer->sendAxisStop(monotonicMs(), WL_POINTER_AXIS_HORIZONTAL_SCROLL);
            if (eis_event_scroll_get_stop_y(e))
                virtualPointer->sendAxisStop(monotonicMs(), WL_POINTER_AXIS_VERTICAL_SCROLL);
            break;
        case EIS_EVENT_SCROLL_DISCRETE:
            if (!virtualPointer) break;
            {
                // EI counts 120 to a wheel notch, which scrolls 15 as libinput has it;
                // partial notches from high-resolution wheels scroll without a step
                const auto scroll = [this](uint32_t axis, int32_t discrete) {
                    if (discrete == 0)
                        return;
                    const auto VALUE = wl_fixed_from_double(discrete * 15.0 / 120.0);
                    virtualPointer->sendAxisSource(WL_POINTER_AXIS_SOURCE_WHEEL);
                    if (discrete / 120 != 0)
                        virtualPointer->sendAxisDiscrete(monotonicMs(), axis, VALUE, discrete / 120);
                    else
                        virtualPointer->sendAxis(monotonicMs(), axis, VALUE);
                };
                scroll(WL_POINTER_AXIS_HORIZONTAL_SCROLL, eis_event_scroll_get_discrete_dx(e));
                scroll(WL_POINTER_AXIS_VERTICAL_SCROLL, eis_event_scroll_get_discrete_dy(e));
            }
            break;
        default:
            break;
    }

    return 0;
}

EmulatedInputServer::SLayoutBox EmulatedInputServer::layoutBox() {
    // the outputs' logical rectangles, as the pointer's regions have them
    double left = 0, top = 0, right = 1, bottom = 1;
    bool   first = true;
    for (auto& o : g_pPortalManager->getAllOutputs()) {
        const auto scale  = o->scale > 0.0 ? o->scale : 1.0;
        const auto x      = o->logicalPositionValid ? o->logicalX : o->x;
        const auto y      = o->logicalPositionValid ? o->logicalY : o->y;
        const auto width  = o->logicalSizeValid ? o->logicalWidth : std::max(1, static_cast<int32_t>(std::lround(o->width / scale)));
        const auto height = o->logicalSizeValid ? o->logicalHeight : std::max(1, static_cast<int32_t>(std::lround(o->height / scale)));
        left              = first ? x : std::min<double>(left, x);
        top               = first ? y : std::min<double>(top, y);
        right             = first ? x + width : std::max<double>(right, x + width);
        bottom            = first ? y + height : std::max<double>(bottom, y + height);
        first             = false;
    }
    return {.x = left, .y = top, .width = right - left, .height = bottom - top};
}

void EmulatedInputServer::ensurePointer() {
    if (client.pointer)
        return;

    Debug::log(LOG, "[EIS] Creating pointer");
    eis_device* pointer = eis_seat_new_device(client.seat);
    eis_device_configure_name(pointer, "captured relative pointer");
    eis_device_configure_capability(pointer, EIS_DEVICE_CAP_POINTER);
    eis_device_configure_capability(pointer, EIS_DEVICE_CAP_POINTER_ABSOLUTE);
    eis_device_configure_capability(pointer, EIS_DEVICE_CAP_BUTTON);
    eis_device_configure_capability(pointer, EIS_DEVICE_CAP_SCROLL);

    for (auto& o : g_pPortalManager->getAllOutputs()) {
        eis_region* r = eis_device_new_region(pointer);

        const auto scale = o->scale > 0.0 ? o->scale : 1.0;
        const auto x     = o->logicalPositionValid ? o->logicalX : o->x;
        const auto y     = o->logicalPositionValid ? o->logicalY : o->y;
        const auto width = o->logicalSizeValid ? o->logicalWidth : std::max(1, static_cast<int32_t>(std::lround(o->width / scale)));
        const auto height = o->logicalSizeValid ? o->logicalHeight : std::max(1, static_cast<int32_t>(std::lround(o->height / scale)));

        eis_region_set_offset(r, x, y);
        eis_region_set_size(r, width, height);
        eis_region_set_physical_scale(r, o->scale);
        eis_region_add(r);
        eis_region_unref(r);
    }

    eis_device_add(pointer);
    eis_device_resume(pointer);

    client.pointer = pointer;
}

void EmulatedInputServer::ensureKeyboard() {
    if (client.keyboard)
        return;

    eis_device* keyboard = eis_seat_new_device(client.seat);
    eis_device_configure_name(keyboard, "captured keyboard");
    eis_device_configure_capability(keyboard, EIS_DEVICE_CAP_KEYBOARD);

    if (keymap.fd >= 0 && keymap.size > 0) {
        Keymap _keymap = openKeymap();
        if (_keymap.fd < 0) {
            eis_device_unref(keyboard);
            return;
        }
        Debug::log(LOG, "Using compositor keymap for EIS keyboard");
        eis_keymap* eis_keymap = eis_device_new_keymap(keyboard, EIS_KEYMAP_TYPE_XKB, _keymap.fd, _keymap.size);
        eis_keymap_add(eis_keymap);
        eis_keymap_unref(eis_keymap);
        close(_keymap.fd);
    }

    eis_device_add(keyboard);
    eis_device_resume(keyboard);

    client.keyboard = keyboard;
}

Keymap EmulatedInputServer::openKeymap() {
    Keymap _keymap;

    void*  src = mmap(nullptr, keymap.size, PROT_READ, MAP_PRIVATE, keymap.fd, 0);
    if (src == MAP_FAILED) {
        Debug::log(ERR, "Failed to mmap the compositor keymap fd");
        return _keymap;
    }

    int keymapFD = allocateSHMFile(keymap.size);
    if (keymapFD < 0) {
        munmap(src, keymap.size);
        Debug::log(ERR, "Failed to create a keymap file for keyboard grab");
        return _keymap;
    }

    char* dst = (char*)mmap(nullptr, keymap.size, PROT_READ | PROT_WRITE, MAP_SHARED, keymapFD, 0);
    if (dst == MAP_FAILED) {
        Debug::log(ERR, "Failed to mmap a keymap file for keyboard grab");
        close(keymapFD);
        munmap(src, keymap.size);
        return _keymap;
    }

    memcpy(dst, src, keymap.size);
    munmap(dst, keymap.size);
    munmap(src, keymap.size);

    _keymap.fd   = keymapFD;
    _keymap.size = keymap.size;

    return _keymap;
}

void EmulatedInputServer::clearPointer() {
    if (!client.pointer)
        return;
    Debug::log(LOG, "[EIS] Clearing pointer");

    eis_device_remove(client.pointer);
    eis_device_unref(client.pointer);
    client.pointer = nullptr;
}

void EmulatedInputServer::clearKeyboard() {
    if (!client.keyboard)
        return;
    Debug::log(LOG, "[EIS] Clearing keyboard");
    releaseVirtualKeys();

    eis_device_remove(client.keyboard);
    eis_device_unref(client.keyboard);
    client.keyboard = nullptr;
}

int EmulatedInputServer::getFileDescriptor() {
    return eis_backend_fd_add_client(eisCtx);
}

void EmulatedInputServer::startEmulating(int sequence) {
    Debug::log(LOG, "[EIS] Start Emulating");

    if (client.pointer)
        eis_device_start_emulating(client.pointer, sequence);

    if (client.keyboard)
        eis_device_start_emulating(client.keyboard, sequence);
}

void EmulatedInputServer::stopEmulating() {
    Debug::log(LOG, "[EIS] Stop Emulating");

    if (client.pointer)
        eis_device_stop_emulating(client.pointer);

    if (client.keyboard)
        eis_device_stop_emulating(client.keyboard);
}

void EmulatedInputServer::setKeymap(Keymap _keymap) {
    if (_keymap.fd < 0 || _keymap.size == 0)
        return;
    const int fd = dup(_keymap.fd);
    if (fd < 0)
        return;
    const void* map = mmap(nullptr, _keymap.size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return;
    }
    // Own the FD: PortalManager can replace/close its copy on keymap updates.
    const std::string text(static_cast<const char*>(map), _keymap.size);
    releaseVirtualKeys();
    const bool valid = keyboardState.setKeymap(text.c_str());
    munmap(const_cast<void*>(map), _keymap.size);
    if (!valid) {
        close(fd);
        Debug::log(ERR, "Failed to compile compositor keyboard map");
        return;
    }
    if (keymap.fd >= 0)
        close(keymap.fd);
    keymap = {.fd = fd, .size = _keymap.size};
}

void EmulatedInputServer::sendVirtualModifiers() {
    if (!virtualKeyboard)
        return;
    virtualKeyboard->sendModifiers(
        keyboardState.modifiers(XKB_STATE_MODS_DEPRESSED),
        keyboardState.modifiers(XKB_STATE_MODS_LATCHED),
        keyboardState.modifiers(XKB_STATE_MODS_LOCKED), keyboardState.group());
}

void EmulatedInputServer::releaseVirtualKeys() {
    for (const auto key : keyboardState.releaseAll()) {
        if (virtualKeyboard)
            virtualKeyboard->sendKey(monotonicMs(), key, false);
    }
    sendVirtualModifiers();
}

void EmulatedInputServer::resetPointer() {
	clearPointer();
	ensurePointer();
}

void EmulatedInputServer::sendMotion(double x, double y) {
    if (!client.pointer)
        return;
    eis_device_pointer_motion(client.pointer, x, y);
}

void EmulatedInputServer::sendKey(uint32_t key, bool pressed) {
    if (!client.keyboard)
        return;
    uint64_t now = eis_now(eisCtx);
    eis_device_keyboard_key(client.keyboard, key, pressed);
    eis_device_frame(client.keyboard, now);
}

void EmulatedInputServer::sendModifiers(uint32_t modsDepressed, uint32_t modsLatched, uint32_t modsLocked, uint32_t group) {
    if (!client.keyboard)
        return;
    uint64_t now = eis_now(eisCtx);
    eis_device_keyboard_send_xkb_modifiers(client.keyboard, modsDepressed, modsLatched, modsLocked, group);
    eis_device_frame(client.keyboard, now);
}

void EmulatedInputServer::sendButton(uint32_t button, bool pressed) {
    if (!client.pointer)
        return;
    eis_device_button_button(client.pointer, button, pressed);
}

void EmulatedInputServer::sendScrollDiscrete(int32_t x, int32_t y) {
    if (!client.pointer)
        return;
    eis_device_scroll_discrete(client.pointer, x, y);
}

void EmulatedInputServer::sendScrollDelta(double x, double y) {
    if (!client.pointer)
        return;
    eis_device_scroll_delta(client.pointer, x, y);
}

void EmulatedInputServer::sendScrollStop(bool x, bool y) {
    if (!client.pointer)
        return;
    eis_device_scroll_stop(client.pointer, x, y);
}

void EmulatedInputServer::sendPointerFrame() {
    if (!client.pointer)
        return;
    uint64_t now = eis_now(eisCtx);
    eis_device_frame(client.pointer, now);
}

void EmulatedInputServer::stopServer() {
    releaseVirtualKeys();
    if (keymap.fd >= 0) {
        close(keymap.fd);
        keymap.fd = -1;
    }
    if (eisSource) {
        eisSource->remove();
        eisSource.reset();
    }
    Debug::log(LOG, "[EIS] Server fd {} destroyed", eis_get_fd(eisCtx));
    eis_unref(eisCtx);
    eisCtx = nullptr;
}
