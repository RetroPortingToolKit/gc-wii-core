// SPDX-License-Identifier: MIT
#pragma once

// GameCube adapter over the consumer-pinned recomp-input-core. The core owns
// controller selection, physical-instance transfer, reconnect identity, the
// saved bindings and digital held state (ri_*). This header owns only the
// GameCube vocabulary: its control list, the existing controllers.cfg text
// format, the SDL3 snapshot backend and the console's analog pad conversion.

#include "gcnllr/native_gx.h"
#include <recomp_input.h>
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <string>
#include <string_view>
#include <vector>

namespace gcnllr::gamecube_input {

enum Control {
    MainLeft, MainRight, MainUp, MainDown, CLeft, CRight, CUp, CDown,
    LAnalog, RAnalog, LClick, RClick, A, B, X, Y, Z, Start,
    DLeft, DRight, DUp, DDown, ControlCount
};
static_assert(ControlCount <= RI_MAX_ACTIONS);
static_assert(SDL_SCANCODE_COUNT <= RI_MAX_KEYS);
static_assert(SDL_GAMEPAD_BUTTON_COUNT <= 32 && SDL_GAMEPAD_AXIS_COUNT <= RI_MAX_AXES);
static_assert(sizeof(bool) == 1, "SDL keyboard state is published to the core byte for byte");

inline constexpr std::array<const char*, ControlCount> labels{
    "Control Stick Left", "Control Stick Right", "Control Stick Up", "Control Stick Down",
    "C Stick Left", "C Stick Right", "C Stick Up", "C Stick Down",
    "L Analog", "R Analog", "L Click", "R Click", "A", "B", "X", "Y", "Z", "Start",
    "D-pad Left", "D-pad Right", "D-pad Up", "D-pad Down",
};

// One shared player record per GameCube port. Keyboard bindings are SDL
// scancodes; pad bindings use the core's SDL standard button/axis encoding.
using Port = ri_player;
using Profile = std::array<Port, 4>;

// Digital controls keep the previous half-travel threshold (16384): the core
// tests axes strictly beyond this raw value.
inline constexpr unsigned digital_threshold = 16383;
// L/R report their digital click only at the end of analog travel.
inline constexpr int click_threshold = 29440;
// Analog sticks from a physical pad ignore this raw centre band.
inline constexpr int stick_deadzone = 4096;

inline constexpr std::array<uint16_t, ControlCount> keyboard_defaults{
    SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT, SDL_SCANCODE_UP, SDL_SCANCODE_DOWN,
    SDL_SCANCODE_J, SDL_SCANCODE_L, SDL_SCANCODE_I, SDL_SCANCODE_K,
    SDL_SCANCODE_S, SDL_SCANCODE_D, SDL_SCANCODE_S, SDL_SCANCODE_D,
    SDL_SCANCODE_X, SDL_SCANCODE_Z, SDL_SCANCODE_C, SDL_SCANCODE_V, SDL_SCANCODE_A,
    SDL_SCANCODE_RETURN, SDL_SCANCODE_KP_4, SDL_SCANCODE_KP_6, SDL_SCANCODE_KP_8,
    SDL_SCANCODE_KP_2,
};

inline constexpr std::array<uint32_t, ControlCount> gamepad_defaults{
    RI_AXIS(SDL_GAMEPAD_AXIS_LEFTX, 0), RI_AXIS(SDL_GAMEPAD_AXIS_LEFTX, 1),
    RI_AXIS(SDL_GAMEPAD_AXIS_LEFTY, 0), RI_AXIS(SDL_GAMEPAD_AXIS_LEFTY, 1),
    RI_AXIS(SDL_GAMEPAD_AXIS_RIGHTX, 0), RI_AXIS(SDL_GAMEPAD_AXIS_RIGHTX, 1),
    RI_AXIS(SDL_GAMEPAD_AXIS_RIGHTY, 0), RI_AXIS(SDL_GAMEPAD_AXIS_RIGHTY, 1),
    RI_AXIS(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 1), RI_AXIS(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 1),
    RI_AXIS(SDL_GAMEPAD_AXIS_LEFT_TRIGGER, 1), RI_AXIS(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, 1),
    RI_BUTTON(SDL_GAMEPAD_BUTTON_SOUTH), RI_BUTTON(SDL_GAMEPAD_BUTTON_EAST),
    RI_BUTTON(SDL_GAMEPAD_BUTTON_WEST), RI_BUTTON(SDL_GAMEPAD_BUTTON_NORTH),
    RI_BUTTON(SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER), RI_BUTTON(SDL_GAMEPAD_BUTTON_START),
    RI_BUTTON(SDL_GAMEPAD_BUTTON_DPAD_LEFT), RI_BUTTON(SDL_GAMEPAD_BUTTON_DPAD_RIGHT),
    RI_BUTTON(SDL_GAMEPAD_BUTTON_DPAD_UP), RI_BUTTON(SDL_GAMEPAD_BUTTON_DPAD_DOWN),
};

inline void copy_text(char* out, size_t capacity, std::string_view text) {
    const size_t count = std::min(text.size(), capacity - 1);
    std::memcpy(out, text.data(), count);
    out[count] = 0;
}

// Default bindings with no device. Unused slots above ControlCount stay zero.
inline Port unassigned_port() {
    Port port{};
    port.deadzone_raw = digital_threshold;
    for (size_t control = 0; control < ControlCount; ++control) {
        port.key_binding[control] = keyboard_defaults[control];
        port.pad_binding[control] = gamepad_defaults[control];
    }
    return port;
}

inline Profile unassigned_profile() {
    Profile result;
    result.fill(unassigned_port());
    return result;
}

inline Profile defaults() {
    Profile result;
    result.fill(unassigned_port());
    result.front().sources = RI_SOURCE_KEYBOARD;
    return result;
}

// A physical identity fits the core's fixed field. Longer OS paths are
// reduced to a stable digest, computed identically for saved and live keys.
inline std::string physical_identity(std::string_view suffix) {
    if (suffix.size() < sizeof(ri_player{}.physical_key))
        return std::string(suffix);
    uint64_t hash = 14695981039346656037ull;
    for (const unsigned char byte : suffix)
        hash = (hash ^ byte) * 1099511628211ull;
    char digest[24];
    std::snprintf(digest, sizeof(digest), "fnv:%016llx", static_cast<unsigned long long>(hash));
    return digest;
}

// controllers.cfg device keys: "keyboard", "" (none) or the model GUID with
// an optional ":path:" or ":serial:" physical suffix.
inline std::string device_key(const Port& port) {
    if (port.sources & RI_SOURCE_GAMEPAD) {
        std::string key = port.guid;
        if (port.physical_key[0])
            key += std::string(":") + port.physical_key;
        return key;
    }
    return port.sources & RI_SOURCE_KEYBOARD ? "keyboard" : "";
}

inline std::string device_key(const ri_device& device) {
    std::string key = device.guid;
    if (device.physical_key[0])
        key += std::string(":") + device.physical_key;
    return key;
}

inline bool set_device_key(Port& port, std::string_view key) {
    port.guid[0] = port.physical_key[0] = 0;
    if (key.empty()) {
        port.sources = RI_SOURCE_NONE;
        return true;
    }
    if (key == "keyboard") {
        port.sources = RI_SOURCE_KEYBOARD;
        return true;
    }
    const auto separator = key.find(':');
    const auto guid = key.substr(0, separator);
    if (guid.empty() || guid.size() >= sizeof(port.guid))
        return false;
    port.sources = RI_SOURCE_GAMEPAD;
    copy_text(port.guid, sizeof(port.guid), guid);
    if (separator != std::string_view::npos) {
        const auto physical = physical_identity(key.substr(separator + 1));
        copy_text(port.physical_key, sizeof(port.physical_key), physical);
    }
    return true;
}

// Version 1 controllers.cfg binding kinds, retained for existing settings.
enum class Kind { None, Key, Button, PositiveAxis, NegativeAxis };

inline bool decode_binding(int kind, int code, bool keyboard, uint16_t& key, uint32_t& pad) {
    if (code < 0)
        return false;
    switch (static_cast<Kind>(kind)) {
        case Kind::None:
            if (code != 0) return false;
            if (keyboard) key = 0;
            else pad = 0;
            return true;
        case Kind::Key:
            if (!keyboard || code <= 0 || code >= SDL_SCANCODE_COUNT) return false;
            key = static_cast<uint16_t>(code);
            return true;
        case Kind::Button:
            if (keyboard || code >= SDL_GAMEPAD_BUTTON_COUNT) return false;
            pad = RI_BUTTON(code);
            return true;
        case Kind::PositiveAxis:
        case Kind::NegativeAxis:
            if (keyboard || code >= SDL_GAMEPAD_AXIS_COUNT) return false;
            pad = RI_AXIS(code, static_cast<Kind>(kind) == Kind::PositiveAxis);
            return true;
    }
    return false;
}

inline void write_pad_binding(std::ostream& output, uint32_t binding) {
    if (binding >= 1u && binding <= 32u)
        output << static_cast<int>(Kind::Button) << ' ' << binding - 1u << ' ';
    else if (binding >= 100u && binding < 1000u)
        output << static_cast<int>((binding - 100u) & 1u ? Kind::PositiveAxis : Kind::NegativeAxis)
               << ' ' << (binding - 100u) / 2u << ' ';
    else
        output << static_cast<int>(Kind::None) << " 0 ";
}

inline bool load(const std::filesystem::path& path, Profile& profile) {
    std::ifstream file(path);
    int version;
    if (!(file >> version) || version != 1)
        return false;
    Profile candidate;
    candidate.fill(unassigned_port());
    for (auto& port : candidate) {
        std::string device, name;
        if (!(file >> std::quoted(device) >> std::quoted(name)) || !set_device_key(port, device))
            return false;
        if (port.sources & RI_SOURCE_GAMEPAD)
            copy_text(port.name, sizeof(port.name), name);
        for (const bool keyboard : {true, false}) {
            for (size_t control = 0; control < ControlCount; ++control) {
                int kind, code;
                if (!(file >> kind >> code) ||
                    !decode_binding(kind, code, keyboard, port.key_binding[control], port.pad_binding[control]))
                    return false;
            }
        }
    }
    profile = candidate;
    return true;
}

inline void serialize(std::ostream& output, const Profile& profile) {
    output << "1\n";
    for (const auto& port : profile) {
        output << std::quoted(device_key(port)) << ' '
               << std::quoted(std::string((port.sources & RI_SOURCE_GAMEPAD) ? port.name : "")) << '\n';
        for (size_t control = 0; control < ControlCount; ++control) {
            if (port.key_binding[control])
                output << static_cast<int>(Kind::Key) << ' ' << port.key_binding[control] << ' ';
            else
                output << static_cast<int>(Kind::None) << " 0 ";
        }
        output << '\n';
        for (size_t control = 0; control < ControlCount; ++control)
            write_pad_binding(output, port.pad_binding[control]);
        output << '\n';
    }
}

inline bool save(const std::filesystem::path& path, const Profile& profile) {
    auto pending = path;
    pending += "." + std::to_string(SDL_GetPerformanceCounter()) + ".tmp";
    std::ofstream file(pending);
    serialize(file, profile);
    file.close();
    const auto from = pending.u8string();
    const auto to = path.u8string();
    const auto* from_bytes = reinterpret_cast<const char*>(from.c_str());
    const auto* to_bytes = reinterpret_cast<const char*>(to.c_str());
    if (file && SDL_RenamePath(from_bytes, to_bytes))
        return true;
    std::error_code error;
    std::filesystem::remove(pending, error);
    return false;
}

// SDL3 backend: identity snapshots for every connected pad. Paths separate
// USB ports even when two pads report the same model GUID and serial; the
// key is independent of connection order. State is filled only for handles
// this backend holds open.
inline std::vector<ri_device> connected_devices() {
    std::vector<ri_device> result;
    int count = 0;
    SDL_JoystickID* ids = SDL_GetGamepads(&count);
    for (int i = 0; i < count; ++i) {
        SDL_Gamepad* pad = SDL_OpenGamepad(ids[i]);
        if (!pad)
            continue;
        ri_device device{};
        device.id = ids[i];
        SDL_GUIDToString(SDL_GetGamepadGUIDForID(ids[i]), device.guid, sizeof(device.guid));
        const char* serial = SDL_GetGamepadSerial(pad);
        const char* path = SDL_GetGamepadPath(pad);
        const char* name = SDL_GetGamepadName(pad);
        if (path && *path)
            copy_text(device.physical_key, sizeof(device.physical_key), physical_identity(std::string("path:") + path));
        else if (serial && *serial)
            copy_text(device.physical_key, sizeof(device.physical_key), physical_identity(std::string("serial:") + serial));
        copy_text(device.name, sizeof(device.name), name && *name ? name : "Gamepad");
        result.push_back(device);
        SDL_CloseGamepad(pad);
    }
    SDL_free(ids);
    return result;
}

inline void read_state(ri_device& device, SDL_Gamepad* pad) {
    device.buttons = 0;
    for (int button = 0; button < SDL_GAMEPAD_BUTTON_COUNT; ++button)
        if (SDL_GetGamepadButton(pad, static_cast<SDL_GamepadButton>(button)))
            device.buttons |= 1u << button;
    for (int axis = 0; axis < SDL_GAMEPAD_AXIS_COUNT; ++axis)
        device.axes[axis] = SDL_GetGamepadAxis(pad, static_cast<SDL_GamepadAxis>(axis));
}

// Raw 0..32767 travel of one binding; keyboard and pad sources combine by
// maximum. Axis directions are unshaped so the pad keeps its analog range.
inline int amount(const Port& port, size_t control, const uint8_t* keys, const ri_device* device) {
    int value = 0;
    const uint16_t key = port.key_binding[control];
    if ((port.sources & RI_SOURCE_KEYBOARD) && keys && key && keys[key])
        value = 32767;
    const uint32_t binding = port.pad_binding[control];
    if ((port.sources & RI_SOURCE_GAMEPAD) && device && binding) {
        int pad = 0;
        if (binding >= 100u && binding < 1000u) {
            const int raw = device->axes[(binding - 100u) / 2u];
            pad = std::clamp((binding - 100u) & 1u ? raw : -raw, 0, 32767);
        } else if (ri_binding_held(device, binding, 0)) {
            pad = 32767;
        }
        value = std::max(value, pad);
    }
    return value;
}

// GameCube pad conversion. Digital buttons come from the core's held mask.
inline GcnllrPad sample(const Port& port, uint32_t held, const uint8_t* keys, const ri_device* device) {
    std::array<int, ControlCount> values;
    for (size_t i = 0; i < ControlCount; ++i)
        values[i] = amount(port, i, keys, device);
    const auto axis = [&](Control negative, Control positive) -> uint8_t {
        const int value = values[positive] - values[negative];
        const int deadzone = device ? stick_deadzone : 0;
        return std::abs(value) <= deadzone ? 128 : static_cast<uint8_t>(128 + value / 256);
    };
    constexpr std::array<std::pair<Control, uint16_t>, 10> buttons{{
        {A,0x100}, {B,0x200}, {X,0x400}, {Y,0x800}, {Start,0x1000}, {Z,0x10},
        {DLeft,1}, {DRight,2}, {DUp,8}, {DDown,4},
    }};
    GcnllrPad result{};
    for (const auto [control, mask] : buttons)
        if (held & (1u << control))
            result.buttons |= mask;
    if (values[LClick] >= click_threshold)
        result.buttons |= 0x40;
    if (values[RClick] >= click_threshold)
        result.buttons |= 0x20;
    result.stick_x = axis(MainLeft, MainRight);
    result.stick_y = axis(MainDown, MainUp);
    result.substick_x = axis(CLeft, CRight);
    result.substick_y = axis(CDown, CUp);
    result.trigger_l = static_cast<uint8_t>(values[LAnalog] / 128);
    result.trigger_r = static_cast<uint8_t>(values[RAnalog] / 128);
    return result;
}

class ControllerPorts {
public:
    ControllerPorts() = default;
    ControllerPorts(const ControllerPorts&) = delete;
    ControllerPorts& operator=(const ControllerPorts&) = delete;
    // Process teardown never calls SDL; the owner stops before SDL shutdown.
    ~ControllerPorts() { ri_destroy(context_); }

    // Saved launcher profile: the player chose each port's device.
    bool start(const char* path) {
        Profile profile;
        if (!load(std::filesystem::u8path(path), profile) || !open(profile, false))
            return false;
        enabled_ = true;
        return true;
    }

    // No saved profile (direct developer runs): port 1 takes the keyboard
    // and the first connected pad together, as the built-in mapping did.
    bool start_default() {
        Profile profile = defaults();
        profile.front().sources = RI_SOURCE_KEYBOARD | RI_SOURCE_GAMEPAD;
        return open(profile, true);
    }

    void stop() {
        for (auto& handle : handles_)
            if (handle.pad)
                SDL_CloseGamepad(handle.pad);
        handles_.clear();
        devices_.clear();
        ri_destroy(context_);
        context_ = nullptr;
        enabled_ = automatic_ = false;
        next_probe_ = 0;
        input_ = {};
    }

    // A saved profile is loaded (exported to the machine and netplay).
    bool enabled() const { return enabled_; }
    bool active() const { return context_ != nullptr; }
    const GcnllrGameCubeInput& input() const { return input_; }
    GcnllrPad& port_input(size_t port) { return input_.ports[port]; }

    int keyboard_port() const {
        for (unsigned i = 0; i < ports; ++i) {
            ri_player player;
            if (context_ && ri_get_player(context_, i, &player) && player.sources == RI_SOURCE_KEYBOARD)
                return static_cast<int>(i);
        }
        return -1;
    }

    // keys is SDL's keyboard state, or null while the window lacks focus.
    void poll(const bool* keys) {
        if (!context_)
            return;
        bool probe = false;
        for (auto handle = handles_.begin(); handle != handles_.end();) {
            if (SDL_GamepadConnected(handle->pad)) {
                ++handle;
                continue;
            }
            SDL_CloseGamepad(handle->pad);
            handle = handles_.erase(handle);
            probe = true;
        }
        const uint64_t now = SDL_GetTicks();
        if (probe || (missing() && now >= next_probe_)) {
            next_probe_ = now + 250;
            devices_ = connected_devices();
            if (devices_.size() > RI_MAX_DEVICES)
                devices_.resize(RI_MAX_DEVICES);
        }
        std::array<uint8_t, SDL_SCANCODE_COUNT> keyboard{};
        if (keys)
            std::memcpy(keyboard.data(), keys, keyboard.size());
        publish(keys ? keyboard.data() : nullptr);
        if (automatic_ && !devices_.empty()) {
            uint32_t id;
            ri_player player;
            if (!ri_player_device_id(context_, 0, &id) && ri_get_player(context_, 0, &player))
                ri_assign(context_, 0, player.sources, devices_.front().id);
        }
        if (claim())
            publish(keys ? keyboard.data() : nullptr);
        input_.connected = 0;
        for (unsigned i = 0; i < ports; ++i) {
            ri_player player;
            ri_get_player(context_, i, &player);
            uint32_t id;
            const ri_device* device = ri_player_device_id(context_, i, &id) ? find(id) : nullptr;
            if (ri_connected(context_, i))
                input_.connected |= 1u << i;
            input_.ports[i] = sample(player, ri_sample(context_, i), keys ? keyboard.data() : nullptr, device);
        }
    }

private:
    static constexpr unsigned ports = 4;
    struct Handle {
        SDL_JoystickID id;
        SDL_Gamepad* pad;
    };

    bool open(const Profile& profile, bool automatic) {
        stop();
        context_ = ri_create(ports, ControlCount, nullptr, nullptr);
        if (!context_ || !ri_restore(context_, profile.data(), profile.size())) {
            stop();
            return false;
        }
        automatic_ = automatic;
        return true;
    }

    bool missing() const {
        for (unsigned i = 0; i < ports; ++i) {
            ri_player player;
            uint32_t id;
            if (ri_get_player(context_, i, &player) && (player.sources & RI_SOURCE_GAMEPAD) &&
                (player.guid[0] || automatic_) && !ri_player_device_id(context_, i, &id))
                return true;
        }
        return false;
    }

    const ri_device* find(uint32_t id) const {
        for (const auto& device : snapshot_)
            if (device.id == id)
                return &device;
        return nullptr;
    }

    void publish(const uint8_t* keys) {
        snapshot_ = devices_;
        for (auto& device : snapshot_)
            for (const auto& handle : handles_)
                if (handle.id == static_cast<SDL_JoystickID>(device.id))
                    read_state(device, handle.pad);
        ri_update(context_, snapshot_.data(), snapshot_.size(), keys, keys ? SDL_SCANCODE_COUNT : 0);
    }

    // Hold open exactly the pads the core selected; returns true when a
    // newly opened pad needs its first state published.
    bool claim() {
        std::array<uint32_t, ports> selected{};
        std::array<bool, ports> live{};
        for (unsigned i = 0; i < ports; ++i)
            live[i] = ri_player_device_id(context_, i, &selected[i]) != 0;
        bool opened = false;
        for (auto handle = handles_.begin(); handle != handles_.end();) {
            bool wanted = false;
            for (unsigned i = 0; i < ports; ++i)
                wanted |= live[i] && static_cast<SDL_JoystickID>(selected[i]) == handle->id;
            if (wanted) {
                ++handle;
                continue;
            }
            SDL_CloseGamepad(handle->pad);
            handle = handles_.erase(handle);
        }
        for (unsigned i = 0; i < ports; ++i) {
            if (!live[i])
                continue;
            const auto id = static_cast<SDL_JoystickID>(selected[i]);
            if (std::any_of(handles_.begin(), handles_.end(), [&](const Handle& h) { return h.id == id; }))
                continue;
            if (SDL_Gamepad* pad = SDL_OpenGamepad(id)) {
                handles_.push_back({id, pad});
                opened = true;
            }
        }
        return opened;
    }

    ri_context* context_ = nullptr;
    std::vector<Handle> handles_;
    std::vector<ri_device> devices_, snapshot_;
    uint64_t next_probe_ = 0;
    bool enabled_ = false, automatic_ = false;
    GcnllrGameCubeInput input_{};
};
}
