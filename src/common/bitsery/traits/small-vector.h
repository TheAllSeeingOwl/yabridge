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

#include <bitsery/traits/core/std_defaults.h>
#include <llvm/small-vector.h>

namespace bitsery {
namespace traits {

/**
 * Growth for the buffers that requests and responses are serialized into.
 * bitsery's default grows to 1.5 times the current size, or to exactly what a
 * write needs if that is more. After one large write, such as a plugin state,
 * the few fields that follow it then grow the buffer by another half of that
 * size, which for a freshly allocated buffer means touching all of it. A large
 * write therefore gets 1/64th of its size as room for what follows.
 */
template <typename Buffer>
inline void increase_serialization_buffer_size(Buffer& container,
                                               size_t min_size) {
    size_t new_size =
        static_cast<size_t>(static_cast<double>(container.size()) * 1.5) + 128;
    new_size -= new_size % 64;
    container.resize(
        std::max({new_size, min_size + min_size / 64, container.capacity()}));
}

template <typename T, unsigned N>
struct ContainerTraits<llvm::SmallVector<T, N>>
    : public StdContainer<llvm::SmallVector<T, N>, true, true> {
    // The small vector implementation needs to be contiguous for this to work
};

template <typename T, unsigned N>
struct BufferAdapterTraits<llvm::SmallVector<T, N>>
    : public StdContainerForBufferAdapter<llvm::SmallVector<T, N>> {
    static void increaseBufferSize(llvm::SmallVector<T, N>& container,
                                   size_t /*curr_size*/,
                                   size_t min_size) {
        increase_serialization_buffer_size(container, min_size);
    }
};

// And the same extensions again for the type erased version

template <typename T>
struct ContainerTraits<llvm::SmallVectorImpl<T>>
    : public StdContainer<llvm::SmallVectorImpl<T>, true, true> {};

template <typename T>
struct BufferAdapterTraits<llvm::SmallVectorImpl<T>>
    : public StdContainerForBufferAdapter<llvm::SmallVectorImpl<T>> {
    static void increaseBufferSize(llvm::SmallVectorImpl<T>& container,
                                   size_t /*curr_size*/,
                                   size_t min_size) {
        increase_serialization_buffer_size(container, min_size);
    }
};

}  // namespace traits
}  // namespace bitsery
