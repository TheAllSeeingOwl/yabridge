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

#ifdef WITH_ARA

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <ARAInterface.h>

/**
 * ARA content reader events as bytes, used in both directions. Notes, tempo
 * entries and bar signatures only hold numbers and are copied as they are.
 * Tunings, key signatures and chords also hold a name pointer, so their fields
 * are written one by one with the name's text in place of the pointer.
 *
 * Returns an empty vector for content types the bridge does not know.
 */
inline std::vector<uint8_t> encode_ara_content_event(ARA::ARAContentType type,
                                                     const void* event) {
    std::vector<uint8_t> bytes;
    if (!event) {
        return bytes;
    }

    const auto push = [&](const void* data, size_t size) {
        const auto* begin = static_cast<const uint8_t*>(data);
        bytes.insert(bytes.end(), begin, begin + size);
    };
    const auto push_name = [&](const char* name) {
        const uint32_t length =
            name ? static_cast<uint32_t>(std::strlen(name)) : 0;
        const uint8_t has_name = name != nullptr;
        push(&has_name, sizeof(has_name));
        push(&length, sizeof(length));
        if (length > 0) {
            push(name, length);
        }
    };

    switch (type) {
        case ARA::kARAContentTypeNotes:
            push(event, sizeof(ARA::ARAContentNote));
            break;
        case ARA::kARAContentTypeTempoEntries:
            push(event, sizeof(ARA::ARAContentTempoEntry));
            break;
        case ARA::kARAContentTypeBarSignatures:
            push(event, sizeof(ARA::ARAContentBarSignature));
            break;
        case ARA::kARAContentTypeStaticTuning: {
            const auto& tuning = *static_cast<const ARA::ARAContentTuning*>(event);
            push(&tuning.concertPitchFrequency,
                 sizeof(tuning.concertPitchFrequency));
            push(&tuning.root, sizeof(tuning.root));
            push(&tuning.tunings, sizeof(tuning.tunings));
            push_name(tuning.name);
        } break;
        case ARA::kARAContentTypeKeySignatures: {
            const auto& key =
                *static_cast<const ARA::ARAContentKeySignature*>(event);
            push(&key.root, sizeof(key.root));
            push(&key.intervals, sizeof(key.intervals));
            push_name(key.name);
            push(&key.position, sizeof(key.position));
        } break;
        case ARA::kARAContentTypeSheetChords: {
            const auto& chord = *static_cast<const ARA::ARAContentChord*>(event);
            push(&chord.root, sizeof(chord.root));
            push(&chord.bass, sizeof(chord.bass));
            push(&chord.intervals, sizeof(chord.intervals));
            push_name(chord.name);
            push(&chord.position, sizeof(chord.position));
        } break;
        default:
            break;
    }

    return bytes;
}

/**
 * Storage for the last event read from one content reader. ARA hands out a
 * pointer to the event, and that pointer has to stay valid until the next
 * read from the same reader or until the reader is destroyed, so every reader
 * needs its own instance of this.
 */
class AraDecodedContentEvent {
   public:
    /**
     * Decode the bytes from `encode_ara_content_event()` into this object.
     * Returns a pointer to the event, or a null pointer if the bytes do not
     * hold an event of this type.
     */
    const void* decode(ARA::ARAContentType type,
                       const std::vector<uint8_t>& bytes) {
        const uint8_t* position = bytes.data();
        const uint8_t* const end = bytes.data() + bytes.size();
        const auto read = [&](void* data, size_t size) {
            if (static_cast<size_t>(end - position) < size) {
                return false;
            }
            std::memcpy(data, position, size);
            position += size;
            return true;
        };
        const auto read_name = [&](const char*& name) {
            uint8_t has_name = 0;
            uint32_t length = 0;
            if (!read(&has_name, sizeof(has_name)) ||
                !read(&length, sizeof(length)) ||
                static_cast<size_t>(end - position) < length) {
                return false;
            }
            name_.assign(reinterpret_cast<const char*>(position), length);
            position += length;
            name = has_name ? name_.c_str() : nullptr;
            return true;
        };

        switch (type) {
            case ARA::kARAContentTypeNotes:
                return read(&note_, sizeof(note_)) ? &note_ : nullptr;
            case ARA::kARAContentTypeTempoEntries:
                return read(&tempo_, sizeof(tempo_)) ? &tempo_ : nullptr;
            case ARA::kARAContentTypeBarSignatures:
                return read(&bar_, sizeof(bar_)) ? &bar_ : nullptr;
            case ARA::kARAContentTypeStaticTuning:
                tuning_ = {};
                return read(&tuning_.concertPitchFrequency,
                            sizeof(tuning_.concertPitchFrequency)) &&
                               read(&tuning_.root, sizeof(tuning_.root)) &&
                               read(&tuning_.tunings, sizeof(tuning_.tunings)) &&
                               read_name(tuning_.name)
                           ? &tuning_
                           : nullptr;
            case ARA::kARAContentTypeKeySignatures:
                key_ = {};
                return read(&key_.root, sizeof(key_.root)) &&
                               read(&key_.intervals, sizeof(key_.intervals)) &&
                               read_name(key_.name) &&
                               read(&key_.position, sizeof(key_.position))
                           ? &key_
                           : nullptr;
            case ARA::kARAContentTypeSheetChords:
                chord_ = {};
                return read(&chord_.root, sizeof(chord_.root)) &&
                               read(&chord_.bass, sizeof(chord_.bass)) &&
                               read(&chord_.intervals,
                                    sizeof(chord_.intervals)) &&
                               read_name(chord_.name) &&
                               read(&chord_.position, sizeof(chord_.position))
                           ? &chord_
                           : nullptr;
            default:
                return nullptr;
        }
    }

   private:
    ARA::ARAContentNote note_{};
    ARA::ARAContentTempoEntry tempo_{};
    ARA::ARAContentBarSignature bar_{};
    ARA::ARAContentTuning tuning_{};
    ARA::ARAContentKeySignature key_{};
    ARA::ARAContentChord chord_{};
    std::string name_;
};

/**
 * What one side keeps for each of the other side's content readers.
 */
struct AraContentReaderState {
    ARA::ARAContentType type = 0;
    // All events of the reader when they came along with its creation, see
    // `YaAra::ContentReaderResponse`. Otherwise every event is fetched on its
    // own.
    bool prefetched = false;
    std::vector<std::vector<uint8_t>> events;
    AraDecodedContentEvent decoded;
};

#endif  // WITH_ARA
