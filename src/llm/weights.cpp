// SPDX-License-Identifier: MIT
//
// See weights.hpp.
#include "crucible/llm/weights.hpp"

// ggml's header for its own backends, for PinnedInPieces: the largest block a
// kind of memory comes in is asked of it, and there is no call to set it. The
// llama.cpp tag is pinned, so a change here is a compile error at the upgrade
// that brings it.
#include <ggml-backend-impl.h>
#include <ggml-backend.h>
#include <ggml.h>
#include <llama.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <memory>
#include <system_error>
#include <thread>

#include "crucible/runtime/devices.hpp"
#include "crucible/util/format.hpp"

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <cerrno>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <unistd.h>
#endif

#if defined(CRUCIBLE_OWN_WEIGHTS)
// In llama.cpp's library, put there by cmake/CrucibleLlama.cmake. The same
// shape as weights::Weight, which is checked below.
struct crucible_weight {
    ggml_tensor* tensor;
    uint64_t     file;
    uint64_t     offset;
    uint64_t     size;
};
using crucible_weight_loader_t = int (*)(const crucible_weight*, std::size_t);
extern "C" LLAMA_API void crucible_set_weight_loader(crucible_weight_loader_t loader);
#endif

namespace crucible::weights {
namespace {

/// The most read and sent in one go. Large enough that a disk is asked for
/// few of them, small enough that a card that also draws the desktop is never
/// held for longer than a couple of frames.
constexpr std::uint64_t kStretch = 32ULL << 20;

/// The most of a card's own kind of memory asked for at once. See
/// PinnedInPieces. 4 GiB took 0.9 s in all in blocks of any size from 4 GiB
/// down to 32 MiB, and 2.3 s in blocks of 16.
constexpr std::size_t kPinned = std::size_t{64} << 20;
std::size_t pinned_at_most(ggml_backend_buffer_type_t) { return kPinned; }

/// What a read past the page cache has to start and end on, and its buffer.
constexpr std::uint64_t kBlock = 4096;

/// Weights this close in the file are read together, the gap with them.
constexpr std::uint64_t kGap = 256ULL << 10;

/// A file read from many threads at once, each saying where.
class File {
public:
    File(const std::filesystem::path& path, bool cached) {
#if defined(_WIN32)
        const DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        plain_ = CreateFileW(path.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (!cached) {
            direct_ = CreateFileW(path.c_str(), GENERIC_READ, share, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_NO_BUFFERING, nullptr);
        }
#else
        plain_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (!cached) {
#  if defined(O_DIRECT)
            // A file system without it says so here, and is read plainly.
            direct_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECT);
#  elif defined(__APPLE__)
            direct_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            if (direct_ >= 0) {
                ::fcntl(direct_, F_NOCACHE, 1);
            }
#  endif
        }
#endif
    }

    ~File() {
#if defined(_WIN32)
        if (plain_ != INVALID_HANDLE_VALUE) { CloseHandle(plain_); }
        if (direct_ != INVALID_HANDLE_VALUE) { CloseHandle(direct_); }
#else
        if (plain_ >= 0) { ::close(plain_); }
        if (direct_ >= 0) { ::close(direct_); }
#endif
    }

    File(const File&)            = delete;
    File& operator=(const File&) = delete;

    bool open() const {
#if defined(_WIN32)
        return plain_ != INVALID_HANDLE_VALUE;
#else
        return plain_ >= 0;
#endif
    }

    /// Read `size` bytes from `offset` to where `room` points to on return,
    /// inside `buffer`, which has room for them and two blocks more and
    /// starts on a block. Past the page cache when it can be.
    bool read(std::uint8_t* buffer, std::uint64_t offset, std::uint64_t size, std::uint8_t*& room) {
        if (direct_works_.load(std::memory_order_relaxed)) {
            const std::uint64_t start = offset - offset % kBlock;
            const std::uint64_t end   = (offset + size + kBlock - 1) / kBlock * kBlock;
            // Short only at the end of the file, where what is wanted ends
            // before what was asked for does.
            if (take(true, buffer, start, end - start) >= offset + size - start) {
                room = buffer + (offset - start);
                return true;
            }
            direct_works_.store(false, std::memory_order_relaxed);
        }
        room = buffer;
        return take(false, buffer, offset, size) == size;
    }

private:
    std::uint64_t take(bool direct, std::uint8_t* to, std::uint64_t offset, std::uint64_t size) const {
        std::uint64_t got = 0;
        while (got < size) {
            // A read of more than 2 GB is cut short by every system.
            const std::uint64_t ask = std::min<std::uint64_t>(size - got, 1ULL << 30);
#if defined(_WIN32)
            const HANDLE from = direct ? direct_ : plain_;
            if (from == INVALID_HANDLE_VALUE) {
                return 0;
            }
            OVERLAPPED at{};
            at.Offset     = static_cast<DWORD>((offset + got) & 0xFFFFFFFFULL);
            at.OffsetHigh = static_cast<DWORD>((offset + got) >> 32);
            DWORD one = 0;
            if (ReadFile(from, to + got, static_cast<DWORD>(ask), &one, &at) == 0 || one == 0) {
                break;
            }
            got += one;
#else
            const int from = direct ? direct_ : plain_;
            if (from < 0) {
                return 0;
            }
            const ssize_t one = ::pread(from, to + got, ask, static_cast<off_t>(offset + got));
            if (one < 0 && errno == EINTR) {
                continue;
            }
            if (one <= 0) {
                break;
            }
            got += static_cast<std::uint64_t>(one);
#endif
            // Past a short read the next would not start on a block.
            if (direct && got % kBlock != 0) {
                break;
            }
        }
        return got;
    }

#if defined(_WIN32)
    HANDLE plain_  = INVALID_HANDLE_VALUE;
    HANDLE direct_ = INVALID_HANDLE_VALUE;
#else
    int plain_  = -1;
    int direct_ = -1;
#endif
    std::atomic<bool> direct_works_{true};
};

/// Memory to read into, on a block. A card's own kind when it has one, which
/// it takes from without a copy in between.
class Buffer {
public:
    Buffer(std::uint64_t size, ggml_backend_dev_t card) {
        const std::uint64_t room = size + 3 * kBlock;
        if (card != nullptr) {
            if (ggml_backend_buffer_type_t pinned = ggml_backend_dev_host_buffer_type(card); pinned != nullptr) {
                pinned_ = ggml_backend_buft_alloc_buffer(pinned, room);
            }
        }
        std::uint8_t* base = nullptr;
        if (pinned_ != nullptr) {
            base = static_cast<std::uint8_t*>(ggml_backend_buffer_get_base(pinned_));
        } else {
            plain_.reset(new std::uint8_t[room]);
            base = plain_.get();
        }
        const auto at = reinterpret_cast<std::uintptr_t>(base);
        data_ = base + (kBlock - at % kBlock) % kBlock;
    }
    ~Buffer() {
        if (pinned_ != nullptr) {
            ggml_backend_buffer_free(pinned_);
        }
    }
    Buffer(const Buffer&)            = delete;
    Buffer& operator=(const Buffer&) = delete;

    std::uint8_t* data() const { return data_; }

private:
    ggml_backend_buffer_t           pinned_ = nullptr;
    std::unique_ptr<std::uint8_t[]> plain_;
    std::uint8_t*                   data_ = nullptr;
};

/// Where a weight goes, and so who reads it.
enum class To {
    Card,     ///< a card's memory, a piece at a time
    Memory,   ///< this machine's, read straight or copied
    Whole,    ///< a buffer that rearranges what it is given, so takes it whole
};

/// One card's weights, or the memory's: what is left of them to read, and how
/// it went.
struct Lane {
    To                       to   = To::Card;
    ggml_backend_dev_t       card = nullptr;
    std::string              name;
    std::vector<Weight>      weights;
    std::vector<Stretch>     stretches;
    std::uint64_t            bytes   = 0;
    int                      readers = 1;
    std::atomic<std::size_t> next{0};
    std::atomic<int>         reading{0};
    std::atomic<long>        ms{0};
};

thread_local Loader* t_loader = nullptr;

#if defined(CRUCIBLE_OWN_WEIGHTS)
int take_weights(const crucible_weight* given, std::size_t count) {
    static_assert(sizeof(crucible_weight) == sizeof(Weight), "the two say the same");
    if (t_loader == nullptr) {
        return -1;   // a load this thread did not ask to do itself
    }
    std::vector<Weight> weights;
    weights.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        weights.push_back(Weight{given[i].tensor, given[i].file, given[i].offset, given[i].size});
    }
    // Nothing thrown goes out through llama.cpp's C boundary.
    try {
        return t_loader->load(weights) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}
#endif

/// The files of the model whose first is `first`, as far as `last`.
std::vector<std::filesystem::path> files_of(const std::string& first, std::uint64_t last) {
    std::vector<std::filesystem::path> files{std::filesystem::path(first)};
    if (last == 0) {
        return files;
    }
    // "name-00001-of-00004.gguf": how many is in the name.
    int count = 0;
    if (const std::size_t of = first.rfind("-of-"); of != std::string::npos) {
        count = std::atoi(first.c_str() + of + 4);
    }
    std::vector<char> prefix(first.size() + 1);
    if (count <= 0 || llama_split_prefix(prefix.data(), prefix.size(), first.c_str(), 0, count) <= 0) {
        return files;
    }
    std::vector<char> name(first.size() + 32);
    for (int n = 1; n < count; ++n) {
        if (llama_split_path(name.data(), name.size(), prefix.data(), n, count) <= 0) {
            return files;
        }
        files.emplace_back(name.data());
    }
    return files;
}

}  // namespace

std::vector<Stretch> stretches_of(const std::vector<Weight>& weights, std::uint64_t most) {
    std::vector<std::size_t> order(weights.size());
    for (std::size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    std::sort(order.begin(), order.end(), [&weights](std::size_t a, std::size_t b) {
        return weights[a].file != weights[b].file ? weights[a].file < weights[b].file
                                                  : weights[a].offset < weights[b].offset;
    });
    std::vector<Stretch> out;
    for (const std::size_t which : order) {
        const Weight& weight = weights[which];
        std::uint64_t at     = 0;
        while (at < weight.size) {
            const std::uint64_t from = weight.offset + at;
            Stretch*            into = out.empty() ? nullptr : &out.back();
            // Goes on in the last stretch when it follows closely and there is
            // room there. The same bytes wanted twice, by a model that uses
            // its embeddings as its output too, are read twice.
            const bool follows = into != nullptr && into->file == weight.file && from >= into->offset + into->size
                              && from - (into->offset + into->size) <= kGap && from - into->offset < most;
            if (!follows) {
                out.push_back(Stretch{weight.file, from, 0, {}});
                into = &out.back();
            }
            const std::uint64_t size = std::min(weight.size - at, most - (from - into->offset));
            into->pieces.push_back(Piece{which, at, from - into->offset, size});
            into->size = from - into->offset + size;
            at += size;
        }
    }
    return out;
}

bool available() {
#if defined(CRUCIBLE_OWN_WEIGHTS)
    return true;
#else
    return false;
#endif
}

Loader::Loader(std::string file, bool cached, ProgressCallback progress, CancelCallback cancel)
    : file_(std::move(file)), cached_(cached), progress_(std::move(progress)), cancel_(std::move(cancel)),
      before_(t_loader) {
#if defined(CRUCIBLE_OWN_WEIGHTS)
    static std::once_flag once;
    std::call_once(once, [] { crucible_set_weight_loader(&take_weights); });
#endif
    t_loader = this;
}

Loader::~Loader() { t_loader = before_; }

bool Loader::load(const std::vector<Weight>& weights) {
    using Clock = std::chrono::steady_clock;
    used_  = true;
    given_ = weights;

    // Who takes what: a lane a card, and one for what stays in memory.
    std::vector<std::unique_ptr<Lane>> lanes;
    std::uint64_t                      total = 0;
    std::uint64_t                      last  = 0;
    for (const Weight& weight : weights) {
        ggml_backend_buffer_t      buffer = weight.tensor->buffer;
        ggml_backend_buffer_type_t type   = buffer != nullptr ? ggml_backend_buffer_get_type(buffer) : nullptr;
        ggml_backend_dev_t         device = type != nullptr ? ggml_backend_buft_get_device(type) : nullptr;
        const bool host = buffer == nullptr || ggml_backend_buffer_is_host(buffer);
        const bool card = !host && device != nullptr && ggml_backend_dev_type(device) != GGML_BACKEND_DEVICE_TYPE_CPU
                       && type == ggml_backend_dev_buffer_type(device);
        const To   to   = host ? To::Memory : card ? To::Card : To::Whole;
        Lane*      lane = nullptr;
        for (const auto& one : lanes) {
            if (one->to == to && (to == To::Memory || one->card == device)) {
                lane = one.get();
            }
        }
        if (lane == nullptr) {
            lanes.push_back(std::make_unique<Lane>());
            lane       = lanes.back().get();
            lane->to   = to;
            lane->card = to == To::Memory ? nullptr : device;
            lane->name = to == To::Memory ? "memory" : device != nullptr ? ggml_backend_dev_name(device) : "a buffer";
        }
        lane->weights.push_back(weight);
        lane->bytes += weight.size;
        total += weight.size;
        last = std::max(last, weight.file);
    }

    std::vector<std::unique_ptr<File>> files;
    for (const std::filesystem::path& path : files_of(file_, last)) {
        files.push_back(std::make_unique<File>(path, cached_));
        if (!files.back()->open()) {
            error_ = "could not open " + path.filename().string();
            return false;
        }
    }
    if (last >= files.size()) {
        error_ = "part " + std::to_string(last + 1) + " of " + std::filesystem::path(file_).filename().string()
               + " is not beside it";
        return false;
    }

    // How many read for each. A card on a slow link is kept busy by two, one
    // reading while the other's goes over; one on a fast link waits for the
    // disk, which is faster asked for several pieces at once.
    const std::vector<ComputeDevice> cards = gpu_devices();
    for (const auto& lane : lanes) {
        double gbps = 0.0;
        for (const ComputeDevice& one : cards) {
            if (one.name == lane->name) {
                gbps = one.link_gbps;
            }
        }
        lane->readers = lane->to == To::Whole ? 1 : gbps > 0.0 && gbps < 3.0 ? 2 : 4;
        if (lane->to != To::Whole) {
            lane->stretches = stretches_of(lane->weights, kStretch);
            lane->readers   = std::max(1, std::min(lane->readers, static_cast<int>(lane->stretches.size())));
        }
    }

    std::atomic<std::uint64_t> sent{0};
    std::atomic<bool>          stop{false};
    std::mutex                 mutex;
    std::condition_variable    changed;
    int                        running = 0;
    const auto                 fail    = [&](const std::string& why) {
        const std::lock_guard<std::mutex> lock(mutex);
        if (error_.empty()) {
            error_ = why;
        }
        stop.store(true);
    };

    // A weight's piece, put where it goes.
    const auto put = [](const Lane& lane, const Weight& weight, const std::uint8_t* data, std::uint64_t at,
                        std::uint64_t size) {
        if (lane.to == To::Memory) {
            std::memcpy(static_cast<std::uint8_t*>(weight.tensor->data) + at, data, size);
        } else {
            ggml_backend_tensor_set(weight.tensor, data, at, size);
        }
    };

    const auto   began = Clock::now();
    const auto   read  = [&](Lane& lane) {
        try {
            if (lane.to == To::Whole) {
                for (std::size_t n = lane.next.fetch_add(1); n < lane.weights.size() && !stop.load();
                     n = lane.next.fetch_add(1)) {
                    const Weight& weight = lane.weights[n];
                    const Buffer  buffer(weight.size, nullptr);
                    std::uint8_t* data = nullptr;
                    if (!files[weight.file]->read(buffer.data(), weight.offset, weight.size, data)) {
                        fail("could not read " + std::filesystem::path(file_).filename().string());
                        break;
                    }
                    put(lane, weight, data, 0, weight.size);
                    sent.fetch_add(weight.size);
                }
            } else {
                const Buffer buffer(kStretch, lane.card);
                for (std::size_t n = lane.next.fetch_add(1); n < lane.stretches.size() && !stop.load();
                     n = lane.next.fetch_add(1)) {
                    const Stretch& stretch = lane.stretches[n];
                    std::uint8_t*  data    = nullptr;
                    if (!files[stretch.file]->read(buffer.data(), stretch.offset, stretch.size, data)) {
                        fail("could not read " + std::filesystem::path(file_).filename().string());
                        break;
                    }
                    for (const Piece& piece : stretch.pieces) {
                        put(lane, lane.weights[piece.weight], data + piece.from, piece.at, piece.size);
                        sent.fetch_add(piece.size);
                    }
                }
            }
        } catch (const std::exception& e) {
            fail(e.what());
        }
        if (lane.reading.fetch_sub(1) == 1) {
            lane.ms.store(static_cast<long>(
                std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - began).count()));
        }
        {
            const std::lock_guard<std::mutex> lock(mutex);
            --running;
        }
        changed.notify_all();
    };

    for (const auto& lane : lanes) {
        lane->reading.store(lane->readers);
        running += lane->readers;
    }
    std::vector<std::thread> readers;
    readers.reserve(static_cast<std::size_t>(running));
    for (const auto& lane : lanes) {
        for (int n = 0; n < lane->readers; ++n) {
            try {
                readers.emplace_back([&read, &lane] { read(*lane); });
            } catch (const std::system_error& e) {
                // No thread to be had. The ones there are stop.
                fail(e.what());
                const std::lock_guard<std::mutex> lock(mutex);
                --running;
            }
        }
    }

    // How far along, and whether it is still wanted, asked from this thread
    // alone: it is the one that called.
    bool stopped = false;
    {
        std::unique_lock<std::mutex> lock(mutex);
        while (running > 0) {
            changed.wait_for(lock, std::chrono::milliseconds(33), [&running] { return running == 0; });
            lock.unlock();
            if (progress_ && total > 0) {
                progress_(static_cast<float>(static_cast<double>(sent.load()) / static_cast<double>(total)));
            }
            if (!stopped && cancel_ && cancel_()) {
                stopped = true;
                stop.store(true);
            }
            lock.lock();
        }
    }
    for (std::thread& reader : readers) {
        reader.join();
    }
    for (const auto& lane : lanes) {
        char seconds[32];
        std::snprintf(seconds, sizeof seconds, "%.1f", static_cast<double>(lane->ms.load()) / 1000.0);
        said_ += (said_.empty() ? "" : ", ") + format::bytes(lane->bytes) + " to " + lane->name + " in " + seconds + " s";
    }
    return !stopped && error_.empty();
}

PinnedInPieces::PinnedInPieces()
    : PinnedInPieces([] {
          std::vector<ggml_backend_buffer_type*> kinds;
          for (std::size_t at = 0; at < ggml_backend_dev_count(); ++at) {
              kinds.push_back(ggml_backend_dev_host_buffer_type(ggml_backend_dev_get(at)));
          }
          return kinds;
      }()) {}

PinnedInPieces::PinnedInPieces(const std::vector<ggml_backend_buffer_type*>& kinds) {
    for (ggml_backend_buffer_type* const kind : kinds) {
        // The cards of one maker share theirs, and it is changed once.
        if (kind == nullptr || kind->iface.get_max_size == &pinned_at_most
            || ggml_backend_buft_get_max_size(kind) <= kPinned) {
            continue;
        }
        changed_.push_back({kind, kind->iface.get_max_size});
        kind->iface.get_max_size = &pinned_at_most;
    }
}

PinnedInPieces::~PinnedInPieces() {
    for (const Changed& changed : changed_) {
        changed.kind->iface.get_max_size = changed.was;
    }
}

}  // namespace crucible::weights
