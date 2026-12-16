// yabridge: a Wine plugin bridge
// Copyright (C) 2020-2026 Robbert van der Helm
//
// This program is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program.  If not, see <https://www.gnu.org/licenses/>.

#pragma once

#include <bitsery/traits/string.h>

#include <cstddef>
#include <cstdint>
#include <exception>
#include <string>
#include <type_traits>

#include "../configuration.h"
#include "../plugins.h"

// Sizes and pointer sized values go over the sockets as fixed 64-bit integers.
// Pointers cannot be passed between the plugin and the host anyway, so these
// only carry handles and sizes.
using native_size_t = uint64_t;
using native_intptr_t = int64_t;

/**
 * The limit for plugin state and other binary blobs we send over a socket.
 * This is the largest container size bitsery can encode, see `writeSize()` in
 * `bitsery/details/adapter_common.h`. A lower limit protects nothing, since
 * the receiving side does not check it. All it does is make bitsery fail an
 * assertion when a plugin's state is larger than that, and that takes the
 * whole process down. The places where a blob comes in check against this
 * limit and report an error instead.
 */
constexpr size_t max_blob_size = 0x3fffffff;

/**
 * The limit for the data of a single SysEx event, for the same reason as
 * `max_blob_size`. Larger events are dropped where they come in.
 */
constexpr size_t max_sysex_size = 1 << 24;

/**
 * The version of the protocol the plugin and the Wine plugin host speak. This
 * has to be increased with every change to a message that gets sent over the
 * sockets, including a change to the fields of a struct some message contains.
 * The two sides only read the bytes they expect, so a plugin and a host that
 * disagree about a message would otherwise misread each other's data without
 * noticing.
 */
constexpr int yabridge_protocol_base_version = 10;

/**
 * The version the two sides compare. A build with ARA support has more
 * messages and more fields in some existing ones than a build without, so the
 * two kinds must not be paired either.
 */
#ifdef WITH_ARA
constexpr int yabridge_protocol_version =
    yabridge_protocol_base_version + 1000;
#else
constexpr int yabridge_protocol_version = yabridge_protocol_base_version;
#endif

/**
 * Separates the yabridge version from the protocol version in the string the
 * Wine plugin host announces itself with, see `make_host_version()`.
 */
constexpr char protocol_version_separator[] = " protocol ";

/**
 * The string the Wine plugin host announces itself with: its version followed
 * by the version of the protocol it speaks. Both travel in the one string that
 * has always been sent, so the handshake itself reads the same for every
 * version on either side.
 */
inline std::string make_host_version(const std::string& version) {
    return version + protocol_version_separator +
           std::to_string(yabridge_protocol_version);
}

/**
 * Get the protocol version from a string made by `make_host_version()`. Returns
 * 0, which no version of the protocol uses, for a host that is too old to
 * announce one.
 */
inline int parse_protocol_version(const std::string& host_version) noexcept {
    const size_t separator_pos = host_version.rfind(protocol_version_separator);
    if (separator_pos == std::string::npos) {
        return 0;
    }

    try {
        return std::stoi(host_version.substr(
            separator_pos + sizeof(protocol_version_separator) - 1));
    } catch (const std::exception&) {
        return 0;
    }
}

/**
 * Get the yabridge version from a string made by `make_host_version()`.
 */
inline std::string strip_protocol_version(const std::string& host_version) {
    return host_version.substr(0,
                               host_version.rfind(protocol_version_separator));
}

/**
 * Whether a request's default-constructed response can safely be sent when
 * handling the request threw an exception. Most responses are simple value
 * types, but some responses contain pointers or references into other objects
 * and would either crash while serializing or look like a successful response.
 * Those requests have to propagate the exception instead.
 *
 * This is specialized for the affected request types in the VST3 and CLAP
 * serialization headers.
 */
template <typename T>
struct is_safe_default_response : std::true_type {};

/**
 * Whether a request variant is serialized as a plain
 * `bitsery::ext::InPlaceVariant{}`, without overloads for particular
 * alternatives. A request of such a variant is sent as the alternative's index
 * followed by the object, which is what the variant serializes to, without
 * first copying the object into a variant. That copy included any plugin state
 * or other data the request carried.
 *
 * This is specialized for the request variants in the VST3 and CLAP
 * serialization headers.
 */
template <typename Request>
struct is_plain_request_variant : std::false_type {};

/**
 * Empty struct for when we have send a response to some operation without any
 * result values.
 */
struct Ack {
    template <typename S>
    void serialize(S&) {}
};

/**
 * A simple wrapper around primitive values for serialization purposes. Bitsery
 * doesn't seem to like serializing plain primitives using `s.object()` even if
 * you define a serialization function.
 */
template <typename T>
class PrimitiveResponse {
   public:
    PrimitiveResponse() noexcept {}
    PrimitiveResponse(T value) noexcept : value_(value) {}

    operator T() const noexcept { return value_; }

    template <typename S>
    void serialize(S& s) {
        s.template value<sizeof(T)>(value_);
    }

   private:
    T value_{};
};

/**
 * Marker struct to indicate the other side (the plugin) should send a copy of
 * the configuration. During this process we will also transmit the version
 * string from the host, so we can show a little warning when the user forgot to
 * rerun `yabridgectl sync` (and the initialization was still successful).
 */
struct WantsConfiguration {
    using Response = Configuration;

    std::string host_version;

    template <typename S>
    void serialize(S& s) {
        s.text1b(host_version, 128);
    }
};

/**
 * An object containing the startup options for hosting a plugin. These options
 * are passed to `yabridge-host.exe` as command line arguments, and they are
 * used directly by group host processes.
 */
struct HostRequest {
    PluginType plugin_type;
    std::string plugin_path;
    std::string endpoint_base_dir;
    pid_t parent_pid;

    template <typename S>
    void serialize(S& s) {
        s.object(plugin_type);
        s.text1b(plugin_path, 4096);
        s.text1b(endpoint_base_dir, 4096);
        s.value4b(parent_pid);
    }
};

template <>
struct std::hash<HostRequest> {
    std::size_t operator()(HostRequest const& params) const noexcept {
        std::hash<string> hasher{};

        return hasher(params.plugin_path) ^
               (hasher(params.endpoint_base_dir) << 1);
    }
};

/**
 * The response sent back after the group host process receives a `HostRequest`
 * object. This only holds the group process's PID because we need to know if
 * the group process crashes while it is initializing the plugin to prevent us
 * from waiting indefinitely for the socket to be connected to.
 */
struct HostResponse {
    pid_t pid;

    template <typename S>
    void serialize(S& s) {
        s.value4b(pid);
    }
};

/**
 * A reference wrapper similar `std::reference_wrapper<T>` that supports default
 * initializing (which is of course UB, but we need this for serialization) and
 * also forwards the `T::Response` type for use with the
 * `TypedMessageHandler`.
 *
 * We use this during audio processing to avoid having to store the actual
 * process data in a temporary object (when we copy it to an
 * `std::variant<Ts...>`) during audio processing. The process data refers to
 * heap data, so copying it would also require performing heap allocations.
 *
 * Since this object only stores a reference to the actual data, serialization
 * must be done using our `bitsery::ext::MessageReference`. On serialization
 * this extension simply reads from the referred object, and on deserialization
 * (when we're actually deserializing into an empty object) we will read into an
 * `std::optional<T>` and then reassign this reference to point to that data, so
 * that the actual backing object can be reused.
 */
template <typename T>
class MessageReference {
   public:
    /**
     * The default constructor is required for our serialization, but it should
     * never be used manually. Calling `.get()` on a default initialized
     * `MessageReference()` results in UB. We'll set the default pointer to
     * `0x1337420` so it's at least obvious where it's coming from if we get a
     * segfault caused by a read to that address.
     */
    MessageReference() noexcept : object_(reinterpret_cast<T*>(0x1337420)) {}

    /**
     * Store a reference in this object.
     */
    MessageReference(T& object) noexcept : object_(&object) {}

    using Response = typename T::Response;

    /**
     * Get the reference to the object. This is the same interface as
     * `std::reference_wrapper<T>`.
     */
    T& get() const noexcept { return *object_; }
    constexpr operator T&() const noexcept { return *object_; }

    // You cannot serialize a reference directly, use the Bitsery extension
    // mentioned above instead

   private:
    T* object_;
};
