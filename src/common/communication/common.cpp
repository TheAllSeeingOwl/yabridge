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

#include "common.h"

#include <random>
#include <sstream>
#include <string>

#include <sys/un.h>

#include "../utils.h"

namespace fs = ghc::filesystem;

/**
 * Used for generating random identifiers.
 */
constexpr char alphanumeric_characters[] =
    "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

/**
 * The longest file name one of our sockets gets inside of the directory
 * `generate_endpoint_base()` returns: the longest prefix used for the sockets
 * that exist once per plugin instance, an instance ID of up to six digits, and
 * the file extension.
 */
constexpr size_t max_socket_file_name_length =
    (sizeof("plugin_host_audio_thread_callback_") - 1) + 6 +
    (sizeof(".sock") - 1);

/**
 * The longest path a Unix domain socket can be bound to, without the
 * terminating null byte.
 */
constexpr size_t max_socket_path_length = sizeof(sockaddr_un::sun_path) - 1;

ghc::filesystem::path generate_endpoint_base(const std::string& plugin_name) {
    fs::path temp_directory = get_temporary_directory();

    // The paths of the sockets inside of this directory have to fit in
    // `sockaddr_un::sun_path`. With a long plugin name they did not, and the
    // plugin then failed to load or hung while loading. The name is only in
    // there to make the directory recognizable, so it is shortened to what
    // fits.
    const size_t length_without_name =
        temp_directory.string().size() + (sizeof("/yabridge-") - 1) +
        (sizeof("-01234567/") - 1) + max_socket_file_name_length;
    const size_t max_name_length =
        length_without_name < max_socket_path_length
            ? max_socket_path_length - length_without_name
            : 0;
    std::string shortened_name = plugin_name;
    if (shortened_name.size() > max_name_length) {
        // A UTF-8 sequence should not be cut in half, so this backs off until
        // the first byte that gets dropped starts a new character
        size_t new_length = max_name_length;
        while (new_length > 0 &&
               (static_cast<unsigned char>(shortened_name[new_length]) &
                0xc0) == 0x80) {
            new_length -= 1;
        }

        shortened_name.resize(new_length);
    }

    // Every character is drawn on its own. `std::sample()` used to pick eight
    // distinct characters in alphabetical order, which leaves far fewer
    // possible names, and its end iterator also left out the last character.
    std::random_device random_device;
    std::mt19937 rng(random_device());
    std::uniform_int_distribution<size_t> character_index(
        0, strlen(alphanumeric_characters) - 1);
    fs::path candidate_endpoint;
    do {
        std::string random_id;
        for (int i = 0; i < 8; i++) {
            random_id += alphanumeric_characters[character_index(rng)];
        }

        // We'll get rid of the file descriptors immediately after accepting the
        // sockets, so putting them inside of a subdirectory would only leave
        // behind an empty directory
        std::ostringstream socket_name;
        socket_name << "yabridge-" << shortened_name << "-" << random_id;

        candidate_endpoint = temp_directory / socket_name.str();
    } while (fs::exists(candidate_endpoint));

    return candidate_endpoint;
}
