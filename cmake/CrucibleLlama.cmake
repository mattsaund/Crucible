# ---------------------------------------------------------------------------
# The one change Crucible makes to llama.cpp.
#
# llama.cpp reads a model's weights and sends them to the cards one card after
# another, so a model split over three waits for all three in a row. On a
# machine whose second and third cards sit on a single PCIe lane that was most
# of a load. The loop that does it is the only place that knows where every
# weight goes, and nothing outside can ask it to do otherwise, so a few lines
# are put in front of it here: when Crucible has a loader of its own set
# (src/llm/weights.cpp), it is handed the list of weights, and fills every
# card at once.
#
# Done by replacing text that has to be there word for word, at configure
# time, in the copy of llama.cpp the build fetched. Done once: a tree changed
# already is left alone. And never in the way of a newer llama.cpp: where the
# text has moved, nothing is changed, a warning says so, and models load as
# llama.cpp loads them.
# ---------------------------------------------------------------------------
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
        string(FIND "${text}" "${${part}_was}" at)
        string(FIND "${text}" "${${part}_was}" last REVERSE)
        if(at EQUAL -1 OR NOT at EQUAL last)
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
