// yabridge: a modern Wine plugin bridge
// Copyright (C) 2020-2024 Robbert van der Helm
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
#include <array>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <system_error>

#include <fcntl.h>
#include <linux/futex.h>
#include <poll.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/local/stream_protocol.hpp>
#include <ghc/filesystem.hpp>

/**
 * The primary channel of a socket that carries the calls made from an audio
 * thread. The bytes go through a ring buffer per direction in shared memory,
 * and a side that has to wait for data sleeps on a futex instead of in a
 * socket read. A round trip costs four futex calls at most, instead of five
 * socket calls, and a wake up is skipped when the other side is not waiting.
 *
 * The socket stays connected. It is what the two sides connect through, and a
 * side that waits checks it every `poll_interval_ms` milliseconds: when the
 * other process died its end of the socket closed, and the wait ends with an
 * end of file error just like a socket read would. `close()` sets a flag in
 * the shared memory and wakes both sides, so a waiting thread on either side
 * returns at once.
 *
 * This implements the `SyncReadStream` and `SyncWriteStream` requirements, so
 * `asio::read()`, `asio::write()`, `read_object()` and `write_object()` work on
 * it as they do on a socket. A message larger than the ring buffer is
 * streamed: the writer waits for the reader to make room.
 *
 * Setting `YABRIDGE_NO_SHM_CHANNEL` in the environment of the listening side
 * (the native plugin, so the DAW's environment) makes this use the socket
 * instead. The connecting side does not look at its own environment: it uses
 * shared memory exactly when the listening side created the object. A plugin
 * group host serves DAWs started with and without the variable, and every
 * connection still agrees with itself.
 *
 * Only one thread may read and one thread may write at a time, which is the
 * same requirement a socket has.
 */
class SharedMemoryStream {
   public:
    /**
     * The size of the ring buffer for each direction. Only the pages that get
     * written to take up memory.
     */
    static constexpr uint32_t capacity = 1 << 18;
    static constexpr int poll_interval_ms = 250;

    /**
     * @param socket The connected (or about to be connected) socket this
     *   channel belongs to.
     * @param endpoint The socket's endpoint, used to name the shared memory
     *   object.
     * @param listen Whether this is the side that listens on the socket. That
     *   side creates the shared memory object, the other side opens it.
     */
    SharedMemoryStream(asio::local::stream_protocol::socket& socket,
                       const asio::local::stream_protocol::endpoint& endpoint,
                       bool listen)
        : socket_(socket),
          name_(shared_memory_name(endpoint)),
          listen_(listen),
          enabled_(!listen || !getenv("YABRIDGE_NO_SHM_CHANNEL")) {
        if (enabled_ && listen_) {
            map(true);
        }
    }

    ~SharedMemoryStream() noexcept {
        if (layout_) {
            munmap(layout_, mapping_size);
        }
        if (enabled_ && listen_ && !unlinked_) {
            shm_unlink(name_.c_str());
        }
    }

    SharedMemoryStream(const SharedMemoryStream&) = delete;
    SharedMemoryStream& operator=(const SharedMemoryStream&) = delete;

    /**
     * Call this right before connecting on the side that does not listen. The
     * listening side created the object before it started listening, and it
     * removes the name once the connection has been accepted, so this has to
     * happen first. When the object does not exist, the listening side runs
     * without shared memory and so does this side, see the class description.
     *
     * @throw std::system_error If the shared memory object exists but cannot
     *   be mapped.
     */
    void before_connect() {
        if (enabled_ && !listen_ && !map(false)) {
            enabled_ = false;
        }
    }

    /**
     * Call this once the socket is connected, on both sides. On the listening
     * side this removes the shared memory object's name, since the other side
     * mapped it before connecting.
     */
    void after_connect() noexcept {
        socket_fd_.store(socket_.native_handle(), std::memory_order_release);
        if (enabled_ && listen_ && !unlinked_) {
            shm_unlink(name_.c_str());
            unlinked_ = true;
        }
    }

    /**
     * Wake up and fail any wait on either side. Called when the socket gets
     * closed.
     */
    void close() noexcept {
        if (!layout_) {
            return;
        }

        layout_->closed.store(1, std::memory_order_seq_cst);
        for (auto& pipe : layout_->pipes) {
            futex_wake(&pipe.head, INT_MAX);
            futex_wake(&pipe.tail, INT_MAX);
        }
    }

    template <typename MutableBufferSequence>
    size_t read_some(const MutableBufferSequence& buffers,
                     std::error_code& ec) {
        if (!layout_) {
            return socket_.read_some(buffers, ec);
        }

        ec = {};
        if (asio::buffer_size(buffers) == 0) {
            return 0;
        }

        Pipe& pipe = layout_->pipes[listen_ ? 1 : 0];
        uint8_t* ring = ring_for(listen_ ? 1 : 0);
        while (true) {
            // Only this side moves the tail
            const uint32_t tail = pipe.tail.load(std::memory_order_relaxed);
            const uint32_t head = pipe.head.load(std::memory_order_acquire);
            if (head != tail) {
                const uint32_t available = head - tail;
                const uint32_t offset = tail & (capacity - 1);
                const uint32_t first = std::min(available, capacity - offset);
                const std::array<asio::const_buffer, 2> source{
                    asio::const_buffer(ring + offset, first),
                    asio::const_buffer(ring, available - first)};
                const size_t read = asio::buffer_copy(buffers, source);

                pipe.tail.store(tail + static_cast<uint32_t>(read),
                                std::memory_order_seq_cst);
                if (pipe.writer_waiting.load(std::memory_order_seq_cst)) {
                    futex_wake(&pipe.tail, 1);
                }

                return read;
            }

            if (layout_->closed.load(std::memory_order_acquire)) {
                ec = asio::error::eof;
                return 0;
            }

            // Announce the wait before checking once more, so the writer
            // either sees the announcement or this sees the new data. The
            // futex call itself fails right away if the head moved.
            pipe.reader_waiting.store(1, std::memory_order_seq_cst);
            if (pipe.head.load(std::memory_order_seq_cst) == tail &&
                !layout_->closed.load(std::memory_order_seq_cst)) {
                if (!futex_wait(&pipe.head, tail) && peer_gone()) {
                    pipe.reader_waiting.store(0, std::memory_order_relaxed);
                    ec = asio::error::eof;
                    return 0;
                }
            }
            pipe.reader_waiting.store(0, std::memory_order_relaxed);
        }
    }

    template <typename ConstBufferSequence>
    size_t write_some(const ConstBufferSequence& buffers, std::error_code& ec) {
        if (!layout_) {
            return socket_.write_some(buffers, ec);
        }

        ec = {};
        if (asio::buffer_size(buffers) == 0) {
            return 0;
        }

        Pipe& pipe = layout_->pipes[listen_ ? 0 : 1];
        uint8_t* ring = ring_for(listen_ ? 0 : 1);
        while (true) {
            if (layout_->closed.load(std::memory_order_acquire)) {
                ec = asio::error::broken_pipe;
                return 0;
            }

            // Only this side moves the head
            const uint32_t head = pipe.head.load(std::memory_order_relaxed);
            const uint32_t tail = pipe.tail.load(std::memory_order_acquire);
            const uint32_t free_space = capacity - (head - tail);
            if (free_space > 0) {
                const uint32_t offset = head & (capacity - 1);
                const uint32_t first = std::min(free_space, capacity - offset);
                const std::array<asio::mutable_buffer, 2> destination{
                    asio::mutable_buffer(ring + offset, first),
                    asio::mutable_buffer(ring, free_space - first)};
                const size_t written = asio::buffer_copy(destination, buffers);

                pipe.head.store(head + static_cast<uint32_t>(written),
                                std::memory_order_seq_cst);
                if (pipe.reader_waiting.load(std::memory_order_seq_cst)) {
                    futex_wake(&pipe.head, 1);
                }

                return written;
            }

            pipe.writer_waiting.store(1, std::memory_order_seq_cst);
            if (pipe.tail.load(std::memory_order_seq_cst) == tail &&
                !layout_->closed.load(std::memory_order_seq_cst)) {
                if (!futex_wait(&pipe.tail, tail) && peer_gone()) {
                    pipe.writer_waiting.store(0, std::memory_order_relaxed);
                    ec = asio::error::broken_pipe;
                    return 0;
                }
            }
            pipe.writer_waiting.store(0, std::memory_order_relaxed);
        }
    }

    template <typename MutableBufferSequence>
    size_t read_some(const MutableBufferSequence& buffers) {
        std::error_code ec;
        const size_t read = read_some(buffers, ec);
        if (ec) {
            throw std::system_error(ec);
        }
        return read;
    }

    template <typename ConstBufferSequence>
    size_t write_some(const ConstBufferSequence& buffers) {
        std::error_code ec;
        const size_t written = write_some(buffers, ec);
        if (ec) {
            throw std::system_error(ec);
        }
        return written;
    }

   private:
    /**
     * One direction. The listening side writes to `pipes[0]` and reads from
     * `pipes[1]`. `head` and `tail` count bytes modulo 2^32 and double as the
     * futex words. Every field sits on its own cache line so the two sides do
     * not slow each other down.
     */
    struct Pipe {
        alignas(64) std::atomic<uint32_t> head;
        alignas(64) std::atomic<uint32_t> tail;
        alignas(64) std::atomic<uint32_t> reader_waiting;
        alignas(64) std::atomic<uint32_t> writer_waiting;
    };

    struct Layout {
        alignas(64) std::atomic<uint32_t> closed;
        Pipe pipes[2];
    };

    static_assert(std::atomic<uint32_t>::is_always_lock_free);
    static_assert(sizeof(Layout) <= 4096);

    static constexpr size_t header_size = 4096;
    static constexpr size_t mapping_size = header_size + 2 * capacity;

    static std::string shared_memory_name(
        const asio::local::stream_protocol::endpoint& endpoint) {
        const ghc::filesystem::path path(endpoint.path());
        return "/" + path.parent_path().filename().string() + "-" +
               path.filename().string();
    }

    /**
     * Create or open the object and map it. Returns `false` instead of
     * throwing when the object to open does not exist.
     */
    bool map(bool create) {
        int fd = -1;
        if (create) {
            fd = shm_open(name_.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
            if (fd == -1 && errno == EEXIST) {
                // Left behind by a process that crashed, the names contain a
                // random part so it cannot belong to anything still running
                shm_unlink(name_.c_str());
                fd = shm_open(name_.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
            }
            if (fd != -1 &&
                ftruncate(fd, static_cast<off_t>(mapping_size)) == -1) {
                const int error = errno;
                ::close(fd);
                shm_unlink(name_.c_str());
                throw std::system_error(error, std::system_category(),
                                        "ftruncate " + name_);
            }
        } else {
            fd = shm_open(name_.c_str(), O_RDWR, 0);
            if (fd == -1 && errno == ENOENT) {
                return false;
            }
        }
        if (fd == -1) {
            throw std::system_error(errno, std::system_category(),
                                    "shm_open " + name_);
        }

        void* mapping = mmap(nullptr, mapping_size, PROT_READ | PROT_WRITE,
                             MAP_SHARED, fd, 0);
        const int error = errno;
        ::close(fd);
        if (mapping == MAP_FAILED) {
            throw std::system_error(error, std::system_category(),
                                    "mmap " + name_);
        }

        // A new object is zero filled, which is the initial state
        layout_ = static_cast<Layout*>(mapping);
        return true;
    }

    uint8_t* ring_for(int pipe) const noexcept {
        return reinterpret_cast<uint8_t*>(layout_) + header_size +
               static_cast<size_t>(pipe) * capacity;
    }

    /**
     * Wait until the word changes from `expected`, at most
     * `poll_interval_ms`. Returns `false` only when the wait timed out.
     */
    static bool futex_wait(std::atomic<uint32_t>* word,
                           uint32_t expected) noexcept {
        timespec timeout{0, poll_interval_ms * 1000000L};
        const long result =
            syscall(SYS_futex, reinterpret_cast<uint32_t*>(word), FUTEX_WAIT,
                    expected, &timeout, nullptr, 0);
        return !(result == -1 && errno == ETIMEDOUT);
    }

    static void futex_wake(std::atomic<uint32_t>* word, int count) noexcept {
        syscall(SYS_futex, reinterpret_cast<uint32_t*>(word), FUTEX_WAKE, count,
                nullptr, nullptr, 0);
    }

    /**
     * Whether the other side hung up its end of the socket, which happens when
     * it closed the socket or when its process died. Nothing else goes over
     * the primary socket while this channel is in use, so any event on it
     * means the connection is gone.
     */
    bool peer_gone() noexcept {
        // This runs on a waiting thread while another thread may be closing
        // the socket, so it does not touch the asio socket. `close()` sets the
        // flag before the socket gets closed, so a descriptor that is already
        // gone shows up as closed here first.
        const int socket_fd = socket_fd_.load(std::memory_order_acquire);
        if (layout_->closed.load(std::memory_order_acquire) || socket_fd < 0) {
            return true;
        }

        pollfd fd{.fd = socket_fd, .events = POLLIN | POLLRDHUP, .revents = 0};
        return poll(&fd, 1, 0) > 0 &&
               (fd.revents & (POLLIN | POLLRDHUP | POLLHUP | POLLERR));
    }

    asio::local::stream_protocol::socket& socket_;
    const std::string name_;
    const bool listen_;
    bool enabled_;
    bool unlinked_ = false;
    /**
     * The socket's descriptor, stored once it is connected. See `peer_gone()`.
     */
    std::atomic<int> socket_fd_ = -1;
    Layout* layout_ = nullptr;
};
