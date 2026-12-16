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

#include "plugin.h"

#include <clap/ext/audio-ports-config.h>
#include <clap/ext/audio-ports.h>
#include <clap/ext/gui.h>
#include <clap/ext/latency.h>
#include <clap/ext/note-name.h>
#include <clap/ext/note-ports.h>
#include <clap/ext/params.h>
#include <clap/ext/render.h>
#include <clap/ext/state.h>
#include <clap/ext/tail.h>
#include <clap/ext/voice-info.h>

#include "version.h"

namespace clap {
namespace plugin {

/**
 * A descriptor string that may be missing, cut to what can be sent.
 */
static std::optional<std::string> optional_string(const char* string) {
    return string ? std::optional(
                        bounded_string(string, Descriptor::max_string_length))
                  : std::nullopt;
}

Descriptor::Descriptor(const clap_plugin_descriptor_t& original)
    : clap_version(original.clap_version),
      // Every string is cut to what can be sent, and a missing ID or name
      // becomes an empty string instead of an assertion failure
      id(bounded_string(original.id, max_string_length)),
      name(bounded_string(original.name, max_string_length)),
      vendor(optional_string(original.vendor)),
      url(optional_string(original.url)),
      manual_url(optional_string(original.manual_url)),
      support_url(optional_string(original.support_url)),
      version(optional_string(original.version)),
      description(optional_string(original.description)) {
    // The features array is stored as an envp-style null terminated array
    const char* const* orig_features = original.features;
    if (orig_features) {
        while (*orig_features && features.size() < max_num_features) {
            features.push_back(
                bounded_string(*orig_features, max_string_length));
            orig_features++;
        }
    }
}

const clap_plugin_descriptor_t* Descriptor::get() const {
    // This should be the minimum of yabridge's supported CLAP version and
    // the plugin's supported CLAP version
    clap_version_t supported_clap_version = clamp_clap_version(clap_version);

    // `features_ptrs` needs to be populated as an envp-style null terminated
    // array
    features_ptrs.resize(features.size() + 1);
    for (size_t i = 0; i < features.size(); i++) {
        features_ptrs[i] = features[i].c_str();
    }
    features_ptrs[features.size()] = nullptr;

    clap_descriptor = clap_plugin_descriptor_t{
        .clap_version = supported_clap_version,
        .id = id.c_str(),
        .name = name.c_str(),
        .vendor = vendor ? vendor->c_str() : nullptr,
        .url = url ? url->c_str() : nullptr,
        .manual_url = manual_url ? manual_url->c_str() : nullptr,
        .support_url = support_url ? support_url->c_str() : nullptr,
        .version = version ? version->c_str() : nullptr,
        .description = description ? description->c_str() : nullptr,
        .features = features_ptrs.data(),
    };

    return &clap_descriptor;
}

std::array<std::pair<bool, const char*>, 11> SupportedPluginExtensions::list()
    const noexcept {
    return {std::pair(supports_audio_ports, CLAP_EXT_AUDIO_PORTS),
            std::pair(supports_audio_ports_config, CLAP_EXT_AUDIO_PORTS_CONFIG),
            std::pair(supports_gui, CLAP_EXT_GUI),
            std::pair(supports_latency, CLAP_EXT_LATENCY),
            std::pair(supports_note_name, CLAP_EXT_NOTE_NAME),
            std::pair(supports_note_ports, CLAP_EXT_NOTE_PORTS),
            std::pair(supports_params, CLAP_EXT_PARAMS),
            std::pair(supports_render, CLAP_EXT_RENDER),
            std::pair(supports_state, CLAP_EXT_STATE),
            std::pair(supports_tail, CLAP_EXT_TAIL),
            std::pair(supports_voice_info, CLAP_EXT_VOICE_INFO)};
}

}  // namespace plugin
}  // namespace clap
