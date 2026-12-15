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

#include <vector>

#include <bitsery/traits/vector.h>
#include <pluginterfaces/vst/ivsteditcontroller.h>
#include <pluginterfaces/vst/ivstmidicontrollers.h>

#include "../../common.h"
#include "../base.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"

/**
 * Wraps around `IMidiMapping` for serialization purposes. This is instantiated
 * as part of `Vst3PluginProxy`.
 */
class YaMidiMapping : public Steinberg::Vst::IMidiMapping {
   public:
    /**
     * These are the arguments for creating a `YaMidiMapping`.
     */
    struct ConstructArgs {
        ConstructArgs() noexcept;

        /**
         * Check whether an existing implementation implements `IMidiMapping`
         * and read arguments from it.
         */
        ConstructArgs(Steinberg::IPtr<Steinberg::FUnknown> object) noexcept;

        /**
         * Whether the object supported this interface.
         */
        bool supported = false;

        template <typename S>
        void serialize(S& s) {
            s.value1b(supported);
        }
    };

    /**
     * Instantiate this instance with arguments read from another interface
     * implementation.
     */
    YaMidiMapping(ConstructArgs&& args) noexcept;

    virtual ~YaMidiMapping() noexcept = default;

    inline bool supported() const noexcept { return arguments_.supported; }

    /**
     * The response code and returned parameter ID for a call to
     * `IMidiMapping::getMidiControllerAssignment(bus_index, channel,
     * midi_controller_number, &id)`.
     */
    struct GetMidiControllerAssignmentResponse {
        UniversalTResult result;
        Steinberg::Vst::ParamID id;

        template <typename S>
        void serialize(S& s) {
            s.object(result);
            s.value4b(id);
        }
    };

    /**
     * Message to pass through a call to
     * `IMidiMapping::getMidiControllerAssignment(bus_index, channel,
     * midi_controller_number, &id)` to the Wine plugin host.
     */
    struct GetMidiControllerAssignment {
        using Response = GetMidiControllerAssignmentResponse;

        native_size_t instance_id;

        int32 bus_index;
        int16 channel;
        Steinberg::Vst::CtrlNumber midi_controller_number;

        template <typename S>
        void serialize(S& s) {
            s.value8b(instance_id);
            s.value4b(bus_index);
            s.value2b(channel);
            s.value2b(midi_controller_number);
        }
    };

    /**
     * The number of channels `GetMidiControllerAssignments` covers.
     */
    static constexpr int16 batched_channels = 16;
    /**
     * The number of controllers per channel `GetMidiControllerAssignments`
     * covers, starting at controller 0.
     */
    static constexpr int16 batched_controllers =
        Steinberg::Vst::kCountCtrlNumber;

    /**
     * The assignments for every controller on every channel of one bus, with
     * the entry for a channel and a controller stored at index `channel *
     * batched_controllers + controller`. This is empty if the other side could
     * not answer.
     *
     * @see GetMidiControllerAssignments
     */
    struct GetMidiControllerAssignmentsResponse {
        std::vector<GetMidiControllerAssignmentResponse> assignments;

        template <typename S>
        void serialize(S& s) {
            s.container(assignments, 1 << 16);
        }
    };

    /**
     * Calls `IMidiMapping::getMidiControllerAssignment()` for every controller
     * on every channel of a bus in one go. REAPER asks for all of these, one
     * call at a time, every time a track with an instrument on it gets
     * selected. Sent one by one that is more than two thousand round trips
     * (https://github.com/robbert-vdh/yabridge/issues/483).
     */
    struct GetMidiControllerAssignments {
        using Response = GetMidiControllerAssignmentsResponse;

        native_size_t instance_id;

        int32 bus_index;

        template <typename S>
        void serialize(S& s) {
            s.value8b(instance_id);
            s.value4b(bus_index);
        }
    };

    virtual tresult PLUGIN_API getMidiControllerAssignment(
        int32 busIndex,
        int16 channel,
        Steinberg::Vst::CtrlNumber midiControllerNumber,
        Steinberg::Vst::ParamID& id /*out*/) override = 0;

   protected:
    ConstructArgs arguments_;
};

#pragma GCC diagnostic pop
