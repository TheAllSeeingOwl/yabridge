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

#include "ara-main-factory-proxy.h"

#include "../vst3.h"

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdelete-non-virtual-dtor"
IMPLEMENT_FUNKNOWN_METHODS(YaMainFactoryImpl,
                           ARA::IMainFactory,
                           ARA::IMainFactory::iid)
#pragma GCC diagnostic pop

YaMainFactoryImpl::YaMainFactoryImpl(Vst3PluginBridge& bridge,
                                     YaAraFactory&& factory) noexcept
    : ara_factory_(bridge.ara_factory(std::move(factory))) {
    // Without this the reference count starts at whatever the memory held,
    // and the object was never freed
    FUNKNOWN_CTOR
}

YaMainFactoryImpl::~YaMainFactoryImpl() noexcept {
    FUNKNOWN_DTOR
}

const ARA::ARAFactory* PLUGIN_API YaMainFactoryImpl::getFactory() {
    return ara_factory_;
}

#endif  // WITH_ARA
