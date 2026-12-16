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

#include "parameter-changes.h"

YaParameterChanges::YaParameterChanges() noexcept {FUNKNOWN_CTOR}

YaParameterChanges::~YaParameterChanges() noexcept {
    FUNKNOWN_DTOR
}

void YaParameterChanges::clear() noexcept {
    num_queues_ = 0;
}

void YaParameterChanges::resize(size_t num_queues) {
    while (queues_.size() < num_queues) {
        queues_.push_back(std::make_unique<YaParamValueQueue>());
    }
    num_queues_ = num_queues;
}

void YaParameterChanges::repopulate(
    Steinberg::Vst::IParameterChanges& original_queues) {
    // Copy over all parameter change queues. `getParameterCount()` is signed,
    // and a negative value would turn into a huge `size_t`. More queues than
    // can be sent are dropped.
    const int32 num_queues = original_queues.getParameterCount();
    if (num_queues <= 0) {
        clear();
        return;
    }

    resize(std::min(static_cast<size_t>(num_queues), max_num_queues));
    for (size_t i = 0; i < num_queues_; i++) {
        // A queue the host can't give us is passed on as an empty one, so the
        // indices still line up
        if (Steinberg::Vst::IParamValueQueue* queue =
                original_queues.getParameterData(static_cast<int32>(i))) {
            queues_[i]->repopulate(*queue);
        } else {
            queues_[i]->clear_for_parameter(0);
        }
    }
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdelete-non-virtual-dtor"
IMPLEMENT_FUNKNOWN_METHODS(YaParameterChanges,
                           Steinberg::Vst::IParameterChanges,
                           Steinberg::Vst::IParameterChanges::iid)
#pragma GCC diagnostic pop

size_t YaParameterChanges::num_parameters() const {
    return num_queues_;
}

void YaParameterChanges::write_back_outputs(
    Steinberg::Vst::IParameterChanges& output_queues) const {
    for (size_t i = 0; i < num_queues_; i++) {
        const YaParamValueQueue& queue = *queues_[i];

        // We don't need this, but the SDK requires us to need this
        int32 output_queue_index;
        if (Steinberg::Vst::IParamValueQueue* output_queue =
                output_queues.addParameterData(queue.parameter_id_,
                                               output_queue_index)) {
            queue.write_back_outputs(*output_queue);
        }
    }
}

int32 PLUGIN_API YaParameterChanges::getParameterCount() {
    return static_cast<int32>(num_queues_);
}

Steinberg::Vst::IParamValueQueue* PLUGIN_API
YaParameterChanges::getParameterData(int32 index) {
    if (index >= 0 && static_cast<size_t>(index) < num_queues_) {
        return queues_[static_cast<size_t>(index)].get();
    } else {
        return nullptr;
    }
}

Steinberg::Vst::IParamValueQueue* PLUGIN_API
YaParameterChanges::addParameterData(const Steinberg::Vst::ParamID& id,
                                     int32& index /*out*/) {
    // Like the SDK's implementation, asking for a parameter that already has
    // a queue in this cycle returns that queue
    for (size_t i = 0; i < num_queues_; i++) {
        if (queues_[i]->parameter_id_ == id) {
            index = static_cast<int32>(i);
            return queues_[i].get();
        }
    }

    if (num_queues_ >= max_num_queues) {
        return nullptr;
    }

    index = static_cast<int32>(num_queues_);
    resize(num_queues_ + 1);
    queues_[num_queues_ - 1]->clear_for_parameter(id);

    return queues_[num_queues_ - 1].get();
}
