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

#include <algorithm>
#include <memory>
#include <vector>

#include <pluginterfaces/vst/ivstparameterchanges.h>

#include "base.h"
#include "param-value-queue.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-virtual-dtor"

/**
 * Wraps around `IParameterChanges` for serialization purposes. Used in
 * `YaProcessData`.
 */
class YaParameterChanges : public Steinberg::Vst::IParameterChanges {
   public:
    /**
     * We only provide a default constructor here, because we need to fill the
     * existing object with new data every processing cycle to avoid
     * reallocating a new object every time.
     */
    YaParameterChanges() noexcept;

    virtual ~YaParameterChanges() noexcept;

    /**
     * Remove all parameter changes. Used when a null pointer gets passed to the
     * input parameters field, and so the plugin can output its own parameter
     * changes.
     */
    void clear() noexcept;

    /**
     * Read data from an `IParameterChanges` object into this existing object.
     */
    void repopulate(Steinberg::Vst::IParameterChanges& original_queues);

    DECLARE_FUNKNOWN_METHODS

    /**
     * Return the number of parameter we have parameter change queues for. Used
     * in debug logs.
     */
    size_t num_parameters() const;

    /**
     * Write these changes back to an output parameter changes queue on the
     * `ProcessData` object provided by the host.
     */
    void write_back_outputs(
        Steinberg::Vst::IParameterChanges& output_queues) const;

    // From `IParameterChanges`
    int32 PLUGIN_API getParameterCount() override;
    Steinberg::Vst::IParamValueQueue* PLUGIN_API
    getParameterData(int32 index) override;
    Steinberg::Vst::IParamValueQueue* PLUGIN_API
    addParameterData(const Steinberg::Vst::ParamID& id,
                     int32& index /*out*/) override;

    /**
     * The most queues one object can hold. `addParameterData()` refuses to
     * add more, since the serializer would otherwise fail an assertion.
     */
    static constexpr size_t max_num_queues = 1 << 16;

    template <typename S>
    void serialize(S& s) {
        // When serializing this writes the current count, when deserializing
        // it reads the new count, and `resize()` then makes room for it
        uint32_t num_queues = static_cast<uint32_t>(num_queues_);
        s.value4b(num_queues);
        resize(std::min<size_t>(num_queues, max_num_queues));
        for (size_t i = 0; i < num_queues_; i++) {
            s.object(*queues_[i]);
        }
    }

   private:
    /**
     * Use the first `num_queues` queues, allocating more if needed. Queues
     * are never freed, so this only allocates when an object holds more
     * queues than it ever did before.
     */
    void resize(size_t num_queues);

    /**
     * The parameter value changes queues. Only the first `num_queues_` are in
     * use. Each queue is allocated on its own so that the pointers
     * `addParameterData()` hands out stay valid when more queues get added
     * during the same processing cycle. Plugins hold on to those pointers.
     * This is the same layout the SDK's `ParameterChanges` uses.
     */
    std::vector<std::unique_ptr<YaParamValueQueue>> queues_;
    size_t num_queues_ = 0;
};

#pragma GCC diagnostic pop
