# ---------------------------------------------------------------------------
# The two changes Crucible makes to llama.cpp, both to how a model loads.
#
# Weights, all cards at once. llama.cpp reads a model's weights and sends them
# to the cards one card after another, so a model split over three waits for
# all three in a row. On a machine whose second and third cards sit on a
# single PCIe lane that was most of a load. The loop that does it is the only
# place that knows where every weight goes, and nothing outside can ask it to
# do otherwise, so a few lines are put in front of it here: when Crucible has
# a loader of its own set (src/llm/weights.cpp), it is handed the list of
# weights, and fills every card at once.
#
# A mapped file, a piece at a time. What stays on the processor is the file
# itself, mapped into memory, and llama.cpp maps it and lets go of it in one
# call each. The kernel holds its lock on the program's memory for as long as
# such a call takes, and a window cannot draw a frame without that lock: a
# 5 GB model held it for 126 to 172 ms coming in and 83 to 100 ms going, and
# a larger one for longer. In pieces it takes as long in all, and nobody waits
# two milliseconds. Linux, where that is how a file is mapped.
#
# Both are done by replacing text that has to be there word for word, at
# configure time, in the copy of llama.cpp the build fetched. Done once: a
# tree changed already is left alone. And never in the way of a newer
# llama.cpp: where the text has moved, nothing is changed, a warning says so,
# and models load as llama.cpp loads them.
# ---------------------------------------------------------------------------

# Whether `text` holds `part` once, and no more.
function(_crucible_holds_once text part out_var)
    string(FIND "${text}" "${part}" first)
    string(FIND "${text}" "${part}" last REVERSE)
    if(first EQUAL -1 OR NOT first EQUAL last)
        set(${out_var} FALSE PARENT_SCOPE)
    else()
        set(${out_var} TRUE PARENT_SCOPE)
    endif()
endfunction()

function(crucible_take_weight_loading llama_dir out_var)
    set(${out_var} OFF PARENT_SCOPE)
    set(file "${llama_dir}/src/llama-model.cpp")
    if(NOT EXISTS "${file}")
        message(WARNING "llama.cpp has no src/llama-model.cpp here: weights load one card at a time")
        return()
    endif()
    file(READ "${file}" text)
    string(FIND "${text}" "crucible_set_weight_loader" already)
    if(NOT already EQUAL -1)
        set(${out_var} ON PARENT_SCOPE)
        return()
    endif()

    set(entry_was "bool llama_model_base::load_tensors(llama_model_loader & ml) {")
    set(entry_now [=[// Crucible's loader for the weights (src/llm/weights.cpp in Crucible). Put here
// by its cmake/CrucibleLlama.cmake, and not part of llama.cpp.
struct crucible_weight {
    struct ggml_tensor * tensor;
    uint64_t             file;
    uint64_t             offset;
    uint64_t             size;
};
typedef int (*crucible_weight_loader_t)(const struct crucible_weight * weights, size_t count);
static crucible_weight_loader_t crucible_weight_loader = nullptr;
extern "C" LLAMA_API void crucible_set_weight_loader(crucible_weight_loader_t loader);
void crucible_set_weight_loader(crucible_weight_loader_t loader) { crucible_weight_loader = loader; }

]=])

    set(loop_was "    // load tensor data\n    for (auto & [ctx, bufs] : ctx_bufs) {\n        if (!ml.load_all_data(")
    set(loop_now [=[    // Crucible: all of them at once, by the loader set above. 1 when it loaded
    // them, 0 when it stopped, less when this load is not one it takes.
    int crucible_loaded = -1;
    if (crucible_weight_loader != nullptr && !ml.use_mmap && !ml.check_tensors && !use_mlock && !ml.lazy.any()) {
        std::vector<crucible_weight> weights;
        for (auto & [ctx, bufs] : ctx_bufs) {
            for (ggml_tensor * t = ggml_get_first_tensor(ctx); t != nullptr; t = ggml_get_next_tensor(ctx, t)) {
                if (const auto * weight = ml.get_weight(ggml_get_name(t))) {
                    weights.push_back({t, weight->idx, weight->offs, ggml_nbytes(t)});
                }
            }
        }
        crucible_loaded = crucible_weight_loader(weights.data(), weights.size());
        if (crucible_loaded == 0) {
            return false;
        }
    }

    // load tensor data
    for (auto & [ctx, bufs] : ctx_bufs) {
        if (crucible_loaded > 0) {
            break;
        }
        if (!ml.load_all_data(]=])

    foreach(part entry loop)
        _crucible_holds_once("${text}" "${${part}_was}" there)
        if(NOT there)
            message(WARNING "This llama.cpp loads weights another way than Crucible knows: they load one card at a time")
            return()
        endif()
    endforeach()
    string(REPLACE "${entry_was}" "${entry_now}${entry_was}" text "${text}")
    string(REPLACE "${loop_was}" "${loop_now}" text "${text}")
    file(WRITE "${file}" "${text}")
    message(STATUS "llama.cpp: weights are handed to Crucible's loader")
    set(${out_var} ON PARENT_SCOPE)
endfunction()

function(crucible_map_in_pieces llama_dir)
    set(file "${llama_dir}/src/llama-mmap.cpp")
    set(sorry "This llama.cpp maps a file another way than Crucible knows: a large model on the processor holds the window still as it comes and goes")
    if(NOT EXISTS "${file}")
        message(WARNING "${sorry}")
        return()
    endif()
    file(READ "${file}" text)
    string(FIND "${text}" "crucible_munmap" already)
    if(NOT already EQUAL -1)
        return()
    endif()

    set(top_was "struct llama_mmap::impl {")
    set(top_now [=[// Crucible: a file is mapped, and let go of, a piece at a time. Put here by its
// cmake/CrucibleLlama.cmake, which says why, and not part of llama.cpp.
#ifdef _POSIX_MAPPED_FILES
#ifdef __linux__
#include <time.h>
#ifndef MADV_POPULATE_READ
#define MADV_POPULATE_READ 22
#endif
static const size_t crucible_piece = (size_t) 32 << 20;

// Long enough for whoever waits for the lock to have it.
static void crucible_pause() {
    struct timespec rest = { 0, 20000 };
    nanosleep(&rest, nullptr);
}

// Every page of it in place, as MAP_POPULATE has them. What cannot be read is
// left, as it leaves it. Before Linux 5.14 a page is read to have it there.
static void crucible_populate(void * addr, size_t size) {
    const size_t page = sysconf(_SC_PAGESIZE);
    for (size_t at = 0; at < size; at += crucible_piece) {
        const size_t len = std::min(crucible_piece, size - at);
        if (madvise((char *) addr + at, len, MADV_POPULATE_READ) != 0) {
            if (errno != EINVAL) {
                return;
            }
            for (size_t in = 0; in < len; in += page) {
                (void) *((volatile char *) addr + at + in);
            }
        }
        crucible_pause();
    }
}

static int crucible_munmap(void * addr, size_t size) {
    for (size_t at = 0; at < size; at += crucible_piece) {
        if (munmap((char *) addr + at, std::min(crucible_piece, size - at)) != 0) {
            return -1;
        }
        crucible_pause();
    }
    return 0;
}
#else
static int crucible_munmap(void * addr, size_t size) { return munmap(addr, size); }
#endif
#endif

struct llama_mmap::impl {]=])

    set(flag_was "if (prefetch && lazy_ranges.empty()) { flags |= MAP_POPULATE; }")
    set(flag_now "const bool crucible_whole = prefetch && lazy_ranges.empty();")

    set(mapped_was [=[            throw std::runtime_error(format("mmap failed: %s", strerror(errno)));
        }
]=])
    set(mapped_now [=[            throw std::runtime_error(format("mmap failed: %s", strerror(errno)));
        }
#ifdef __linux__
        if (crucible_whole) { crucible_populate(addr, file->size()); }
#endif
]=])

    set(part_was "if (munmap(next_page_start, len)) {")
    set(part_now "if (crucible_munmap(next_page_start, len)) {")
    set(rest_was "if (munmap((char *) addr + frag.first, frag.second - frag.first)) {")
    set(rest_now "if (crucible_munmap((char *) addr + frag.first, frag.second - frag.first)) {")

    foreach(part top flag mapped part rest)
        _crucible_holds_once("${text}" "${${part}_was}" there)
        if(NOT there)
            message(WARNING "${sorry}")
            return()
        endif()
    endforeach()
    foreach(part top flag mapped part rest)
        string(REPLACE "${${part}_was}" "${${part}_now}" text "${text}")
    endforeach()
    file(WRITE "${file}" "${text}")
    message(STATUS "llama.cpp: files are mapped a piece at a time")
endfunction()
