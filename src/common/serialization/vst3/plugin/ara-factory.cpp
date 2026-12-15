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

#ifdef WITH_ARA

#include <algorithm>
#include <array>
#include <memory>
#include <mutex>

#include "ara-factory.h"

// ---------------------------------------------------------------------------
// Trampoline slots
// ---------------------------------------------------------------------------

namespace {

constexpr int ara_factory_slot_count = 32;

struct Slot {
    bool used = false;
    std::shared_ptr<const AraFactorySlotCallbacks> callbacks;
};

std::mutex& slots_mutex() {
    static std::mutex m;
    return m;
}
std::array<Slot, ara_factory_slot_count>& slots() {
    static std::array<Slot, ara_factory_slot_count> s;
    return s;
}

/**
 * The callbacks of a slot, copied under the lock so they stay alive during the
 * call even if the slot is released at the same time.
 */
std::shared_ptr<const AraFactorySlotCallbacks> slot_callbacks(int slot) {
    std::lock_guard lock(slots_mutex());
    return slots()[slot].callbacks;
}

template <int N>
const ARA::ARADocumentControllerInstance* ARA_CALL
create_trampoline(const ARA::ARADocumentControllerHostInstance* host_instance,
                  const ARA::ARADocumentProperties* properties) {
    const auto callbacks = slot_callbacks(N);
    if (!callbacks || !callbacks->create_document_controller) {
        return nullptr;
    }
    return callbacks->create_document_controller(host_instance, properties);
}

template <int N>
void ARA_CALL
initialize_trampoline(const ARA::ARAInterfaceConfiguration* configuration) {
    const auto callbacks = slot_callbacks(N);
    if (callbacks && callbacks->initialize) {
        callbacks->initialize(configuration);
    }
}

template <int N>
void ARA_CALL uninitialize_trampoline() {
    const auto callbacks = slot_callbacks(N);
    if (callbacks && callbacks->uninitialize) {
        callbacks->uninitialize();
    }
}

struct Trampolines {
    decltype(&create_trampoline<0>) create;
    decltype(&initialize_trampoline<0>) initialize;
    decltype(&uninitialize_trampoline<0>) uninitialize;
};

template <int... Ns>
constexpr std::array<Trampolines, sizeof...(Ns)> make_trampolines(
    std::integer_sequence<int, Ns...>) {
    return {Trampolines{create_trampoline<Ns>, initialize_trampoline<Ns>,
                        uninitialize_trampoline<Ns>}...};
}

constexpr auto trampolines =
    make_trampolines(std::make_integer_sequence<int, ara_factory_slot_count>{});

void ARA_CALL stub_initialize(const ARA::ARAInterfaceConfiguration*) {}
void ARA_CALL stub_uninitialize() {}
const ARA::ARADocumentControllerInstance* ARA_CALL
stub_create_document_controller(const ARA::ARADocumentControllerHostInstance*,
                                const ARA::ARADocumentProperties*) {
    return nullptr;
}

}  // namespace

int acquire_ara_factory_slot(AraFactorySlotCallbacks callbacks) {
    std::lock_guard lock(slots_mutex());
    for (int i = 0; i < ara_factory_slot_count; ++i) {
        if (!slots()[i].used) {
            slots()[i].used = true;
            slots()[i].callbacks =
                std::make_shared<const AraFactorySlotCallbacks>(
                    std::move(callbacks));
            return i;
        }
    }

    return -1;
}

void release_ara_factory_slot(int slot) noexcept {
    if (slot < 0 || slot >= ara_factory_slot_count) {
        return;
    }

    std::lock_guard lock(slots_mutex());
    slots()[slot].used = false;
    slots()[slot].callbacks.reset();
}

// ---------------------------------------------------------------------------
// YaAraFactory
// ---------------------------------------------------------------------------

void YaAraFactory::fill_factory_fields(ARA::ARAFactory& factory) const {
    compatible_archive_id_ptrs_.clear();
    compatible_archive_id_ptrs_.reserve(compatibleDocumentArchiveIDs.size());
    for (const auto& id : compatibleDocumentArchiveIDs) {
        compatible_archive_id_ptrs_.push_back(id.c_str());
    }
    content_type_ptrs_.resize(analyzeableContentTypes.size());
    for (size_t i = 0; i < analyzeableContentTypes.size(); ++i) {
        content_type_ptrs_[i] =
            static_cast<ARA::ARAContentType>(analyzeableContentTypes[i]);
    }

    factory.structSize = std::min(static_cast<ARA::ARASize>(structSize),
                                  sizeof(ARA::ARAFactory));
    factory.lowestSupportedApiGeneration =
        static_cast<ARA::ARAAPIGeneration>(lowestSupportedApiGeneration);
    // The bridge has to understand every call of the generation the host
    // picks, so it does not offer anything newer than it implements
    factory.highestSupportedApiGeneration = std::min(
        static_cast<ARA::ARAAPIGeneration>(highestSupportedApiGeneration),
        yabridge_ara_api_generation);
    factory.factoryID = factoryID.c_str();
    factory.plugInName = plugInName.c_str();
    factory.manufacturerName = manufacturerName.c_str();
    factory.informationURL = informationURL.c_str();
    factory.version = version.c_str();
    factory.documentArchiveID = documentArchiveID.c_str();
    factory.compatibleDocumentArchiveIDsCount =
        static_cast<ARA::ARASize>(compatible_archive_id_ptrs_.size());
    factory.compatibleDocumentArchiveIDs =
        compatible_archive_id_ptrs_.empty() ? nullptr
                                            : compatible_archive_id_ptrs_.data();
    factory.analyzeableContentTypesCount =
        static_cast<ARA::ARASize>(analyzeableContentTypes.size());
    factory.analyzeableContentTypes =
        content_type_ptrs_.empty() ? nullptr : content_type_ptrs_.data();
    factory.supportedPlaybackTransformationFlags =
        static_cast<ARA::ARAPlaybackTransformationFlags>(
            supportedPlaybackTransformationFlags);
    factory.supportsStoringAudioFileChunks =
        static_cast<ARA::ARABool>(supportsStoringAudioFileChunks);
}

ARA::ARAFactory YaAraFactory::to_ara_factory(int slot) const {
    ARA::ARAFactory factory{};
    fill_factory_fields(factory);
    if (slot >= 0 && slot < ara_factory_slot_count) {
        factory.initializeARAWithConfiguration = trampolines[slot].initialize;
        factory.uninitializeARA = trampolines[slot].uninitialize;
        factory.createDocumentControllerWithDocument =
            trampolines[slot].create;
    } else {
        factory.initializeARAWithConfiguration = stub_initialize;
        factory.uninitializeARA = stub_uninitialize;
        factory.createDocumentControllerWithDocument =
            stub_create_document_controller;
    }

    return factory;
}

// ---------------------------------------------------------------------------
// from_ara_factory
// ---------------------------------------------------------------------------

YaAraFactory from_ara_factory(const ARA::ARAFactory* factory) {
    if (!factory)
        return YaAraFactory{};

    YaAraFactory result{};

    result.structSize = static_cast<uint64_t>(factory->structSize);
    result.lowestSupportedApiGeneration =
        static_cast<int32_t>(factory->lowestSupportedApiGeneration);
    result.highestSupportedApiGeneration =
        static_cast<int32_t>(factory->highestSupportedApiGeneration);
    result.factoryID = factory->factoryID ? factory->factoryID : "";
    result.plugInName = factory->plugInName ? factory->plugInName : "";
    result.manufacturerName =
        factory->manufacturerName ? factory->manufacturerName : "";
    result.informationURL =
        factory->informationURL ? factory->informationURL : "";
    result.version = factory->version ? factory->version : "";

    if (ARA_IMPLEMENTS_FIELD(factory, ARAFactory, documentArchiveID))
        result.documentArchiveID =
            factory->documentArchiveID ? factory->documentArchiveID : "";

    if (ARA_IMPLEMENTS_FIELD(factory, ARAFactory, compatibleDocumentArchiveIDsCount) &&
        ARA_IMPLEMENTS_FIELD(factory, ARAFactory, compatibleDocumentArchiveIDs) &&
        factory->compatibleDocumentArchiveIDs) {
        const ARA::ARASize limit =
            std::min(factory->compatibleDocumentArchiveIDsCount,
                     static_cast<ARA::ARASize>(256));
        if (factory->compatibleDocumentArchiveIDsCount > limit) {
            fprintf(stderr,
                    "yabridge: ARA factory reports %u compatibleDocumentArchiveIDs, "
                    "capped at 256\n",
                    static_cast<unsigned int>(factory->compatibleDocumentArchiveIDsCount));
        }
        result.compatibleDocumentArchiveIDs.reserve(limit);
        for (ARA::ARASize i = 0; i < limit; ++i) {
            result.compatibleDocumentArchiveIDs.push_back(
                factory->compatibleDocumentArchiveIDs[i]
                    ? factory->compatibleDocumentArchiveIDs[i]
                    : "");
        }
    }

    if (ARA_IMPLEMENTS_FIELD(factory, ARAFactory, analyzeableContentTypesCount) &&
        ARA_IMPLEMENTS_FIELD(factory, ARAFactory, analyzeableContentTypes) &&
        factory->analyzeableContentTypes) {
        const ARA::ARASize limit =
            std::min(factory->analyzeableContentTypesCount,
                     static_cast<ARA::ARASize>(256));
        if (factory->analyzeableContentTypesCount > limit) {
            fprintf(stderr,
                    "yabridge: ARA factory reports %u analyzeableContentTypes, "
                    "capped at 256\n",
                    static_cast<unsigned int>(factory->analyzeableContentTypesCount));
        }
        result.analyzeableContentTypes.reserve(limit);
        for (ARA::ARASize i = 0; i < limit; ++i) {
            result.analyzeableContentTypes.push_back(
                static_cast<int32_t>(factory->analyzeableContentTypes[i]));
        }
    }

    if (ARA_IMPLEMENTS_FIELD(factory, ARAFactory, supportedPlaybackTransformationFlags))
        result.supportedPlaybackTransformationFlags =
            static_cast<int32_t>(factory->supportedPlaybackTransformationFlags);

    if (ARA_IMPLEMENTS_FIELD(factory, ARAFactory, supportsStoringAudioFileChunks))
        result.supportsStoringAudioFileChunks =
            static_cast<int32_t>(factory->supportsStoringAudioFileChunks);

    return result;
}

#endif  // WITH_ARA
