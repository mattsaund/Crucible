// SPDX-License-Identifier: MIT
//
// The Models tab: what Hugging Face says, read; a repository's files made
// into the options a person chooses between; whether each will run; and a
// download carried on from where it stopped. The replies here are cut down
// from the real ones as they were on 2026-10-23. The network itself is
// asked only when CRUCIBLE_LIVE_HUB is set.
#include "test_helpers.hpp"

#include "crucible/market/downloads.hpp"
#include "crucible/market/hub.hpp"
#include "crucible/market/logos.hpp"
#include "crucible/util/sha256.hpp"
#include "crucible/util/http.hpp"

#include <atomic>
#include <chrono>
#include <fstream>

namespace {

using namespace crucible::market;

const char* const kSearch = R"([
  {"id": "unsloth/Qwen3.8-27B-GGUF", "downloads": 5751118, "likes": 5294,
   "lastModified": "2026-08-20T12:04:25.000Z",
   "gguf": {"total": 27320697856, "architecture": "qwen35", "context_length": 262144,
            "chat_template": "{% if tools %}<tool_call>{% endif %}<think>"},
   "tags": ["gguf", "license:apache-2.0", "conversational"], "gated": false},
  {"id": "someone/Vision-Model-GGUF", "downloads": 10, "likes": 1, "pipeline_tag": "image-text-to-text",
   "gated": "manual", "tags": ["gguf"]},
  {"modelId": "bare/Llama-3.2-1B-Instruct-GGUF"},
  {"no id": true},
  "not even an object"
])";

const char* const kLink =
    R"(<https://huggingface.co/api/models?search=qwen&cursor=abc%3D>; rel="next")";

const char* const kModel = R"({
  "id": "unsloth/Qwen3.8-27B-GGUF", "downloads": 5751118, "likes": 5294,
  "lastModified": "2026-08-20T12:04:25.000Z", "gated": false,
  "cardData": {"base_model": ["Qwen/Qwen3.8-27B"], "license": "apache-2.0"},
  "gguf": {"total": 27320697856, "architecture": "qwen35", "context_length": 262144},
  "siblings": [
    {"rfilename": ".gitattributes", "size": 4175},
    {"rfilename": "BF16/Qwen3.8-27B-BF16-00001-of-00002.gguf", "size": 49986159616},
    {"rfilename": "BF16/Qwen3.8-27B-BF16-00002-of-00002.gguf", "size": 4671576000},
    {"rfilename": "MTP/mtp-Qwen3.8-27B-Q4_0.gguf", "size": 1369590656},
    {"rfilename": "Qwen3.8-27B-Q4_0.gguf", "size": 1024,
     "lfs": {"size": 16056478688, "sha256": "5F4020D9C59B329AAA082A690743E760411DFBB5C4CCD1EF49FB0FD20A6B6A7C"}},
    {"rfilename": "Qwen3.8-27B-UD-Q4_K_XL.gguf", "size": 17559178144},
    {"rfilename": "Qwen3.8-27B-Q8_0.gguf", "size": 29047086048},
    {"rfilename": "README.md", "size": 7455},
    {"rfilename": "imatrix_unsloth.gguf", "size": 13642656},
    {"rfilename": "mmproj-BF16.gguf", "size": 931146432},
    {"rfilename": "mmproj-F16.gguf", "size": 927607488}
  ]
})";

const Option* named(const std::vector<Option>& options, const std::string& name) {
    for (const Option& option : options) {
        if (option.name == name) {
            return &option;
        }
    }
    return nullptr;
}

constexpr std::uint64_t kGiB = 1ULL << 30;

}  // namespace

TEST(a_search_reads_what_each_repository_is_and_can_do) {
    const Page page = parse_search(kSearch, kLink);
    CHECK_EQ(page.listings.size(), std::size_t{3});
    CHECK_EQ(page.next, std::string("https://huggingface.co/api/models?search=qwen&cursor=abc%3D"));
    if (page.listings.size() < 3) {
        return;
    }
    const Listing& qwen = page.listings[0];
    CHECK_EQ(qwen.author, std::string("unsloth"));
    CHECK_EQ(qwen.name, std::string("Qwen3.8-27B-GGUF"));
    CHECK_EQ(qwen.downloads, std::uint64_t{5751118});
    CHECK(qwen.params_b > 27.0 && qwen.params_b < 28.0);
    CHECK_EQ(qwen.architecture, std::string("qwen35"));
    CHECK_EQ(qwen.context, std::uint64_t{262144});
    CHECK_EQ(qwen.license, std::string("apache-2.0"));
    // Told from its chat template, the way LM Studio tells.
    CHECK(qwen.tools);
    CHECK(qwen.reasoning);
    CHECK(!qwen.vision);
    // A license to accept first; pictures read; a size from the name alone.
    CHECK(page.listings[1].gated);
    CHECK(page.listings[1].vision);
    CHECK(page.listings[2].params_b > 0.9 && page.listings[2].params_b < 1.1);
    // The hub counted a draft head; the name says what the model is.
    const Page counted = parse_search(R"([{"id": "a/Big-27B-MTP-GGUF", "gguf": {"total": 1900000000}}])", "");
    CHECK(!counted.listings.empty() && counted.listings[0].params_b == 27.0);
    // No next page is no next page, not a crash.
    CHECK(parse_search("[]", "").next.empty());
    CHECK(parse_search("not json", "").listings.empty());
}

TEST(each_format_is_searched_for_in_its_own_way) {
    const auto asked = [](Format format) { return search_url("qwen 3", format, Sort::Best, 40); };
    CHECK(asked(Format::Gguf).rfind("https://huggingface.co/api/models?filter=gguf&limit=40&search=qwen%203", 0) == 0);
    CHECK(asked(Format::Mlx).find("?filter=mlx&") != std::string::npos);
    CHECK(asked(Format::Exl3).find("?filter=exl3&") != std::string::npos);
    // Nearly everything on the hub is Safetensors, so of those only the ones
    // it says a server of text can run.
    CHECK(asked(Format::Safetensors).find("?filter=safetensors&apps=vllm&") != std::string::npos);
    // OpenVINO's are asked for by their chat template, and of these two a
    // search also says what files there are.
    CHECK(asked(Format::LiteRt).find("?filter=litert-lm&") != std::string::npos);
    CHECK(asked(Format::OpenVino).find("?filter=openvino,conversational&") != std::string::npos);
    CHECK(asked(Format::LiteRt).find("=siblings") != std::string::npos);
    CHECK(asked(Format::OpenVino).find("=siblings") != std::string::npos);
    CHECK(asked(Format::Gguf).find("=siblings") == std::string::npos);
    CHECK(format_from_id("exl3") == Format::Exl3);
    CHECK(format_from_id("safetensors") == Format::Safetensors);
    CHECK(format_from_id("litert") == Format::LiteRt);
    CHECK(format_from_id("openvino") == Format::OpenVino);
    // One there is no search for, and nothing at all.
    CHECK(format_from_id("onnx") == Format::Gguf);
    CHECK(format_from_id("") == Format::Gguf);
    CHECK_EQ(formats().size(), std::size_t{6});
}

TEST(what_is_only_kept_in_safetensors_is_no_model_in_that_format) {
    const char* const found = R"([
      {"id": "Qwen/Qwen4-35B-A3B", "pipeline_tag": "image-text-to-text", "tags": ["transformers", "safetensors"],
       "safetensors": {"parameters": {"BF16": 56823261808, "I64": 35}, "total": 56823261843}},
      {"id": "a/Qwen4-35B-A3B-GGUF", "tags": ["gguf", "safetensors"]},
      {"id": "a/Qwen4-35B-A3B-MLX-4bit", "tags": ["mlx", "safetensors"]},
      {"id": "a/Qwen4-35B-A3B-exl3-4.0bpw", "tags": ["safetensors", "exl3"]},
      {"id": "a/qwen3.5-0.8b-hw3-lora", "tags": ["safetensors", "base_model:adapter:Qwen/Qwen3.5-0.8B"]},
      {"id": "a/tuned", "tags": ["peft", "safetensors"]},
      {"id": "unsloth/Qwen3-8B-bnb-4bit", "tags": ["transformers", "safetensors"],
       "safetensors": {"parameters": {"BF16": 622854144, "F32": 100, "U8": 3792658432}, "total": 4415512676}}
    ])";
    const auto ids = [&](Format format) {
        std::string out;
        for (const Listing& listing : parse_search(found, "", format).listings) {
            out += listing.name + " ";
        }
        return out;
    };
    CHECK_EQ(ids(Format::Safetensors), std::string("Qwen4-35B-A3B Qwen3-8B-bnb-4bit "));
    CHECK_EQ(ids(Format::Exl3), std::string("Qwen4-35B-A3B Qwen4-35B-A3B-exl3-4.0bpw Qwen3-8B-bnb-4bit "));
    CHECK_EQ(parse_search(found, "", Format::Gguf).listings.size(), std::size_t{7});
    // Two weights to a number at four bits, and the numbers are what the hub
    // counts: the name knows better.
    CHECK(parse_search(found, "", Format::Safetensors).listings.back().params_b == 8.0);
}

TEST(best_match_keeps_what_is_in_use_now_first_and_orders_the_rest_by_use) {
    std::vector<Listing> listings(4);
    listings[0].id = "new/tiny";     listings[0].trending = 2;  listings[0].downloads = 29;    listings[0].likes = 2;
    listings[1].id = "some/one";     listings[1].downloads = 304;
    listings[2].id = "unsloth/x";    listings[2].downloads = 66408; listings[2].likes = 27;
    listings[3].id = "hot/new";      listings[3].trending = 300; listings[3].downloads = 1000;
    rank_best(listings);
    CHECK_EQ(listings[0].id, std::string("hot/new"));
    CHECK_EQ(listings[1].id, std::string("unsloth/x"));
}

TEST(a_quantization_is_read_from_a_name_at_its_boundaries) {
    CHECK_EQ(quant_of("Qwen3.8-27B-Q4_K_M.gguf"), std::string("Q4_K_M"));
    CHECK_EQ(quant_of("Qwen3.8-27B-UD-Q4_K_XL.gguf"), std::string("UD-Q4_K_XL"));
    CHECK_EQ(quant_of("Qwen3.8-27B-BF16-00001-of-00002.gguf"), std::string("BF16"));
    CHECK_EQ(quant_of("gpt-oss-20b-MXFP4.gguf"), std::string("MXFP4"));
    CHECK_EQ(quant_of("model.IQ2_XXS.gguf"), std::string("IQ2_XXS"));
    CHECK_EQ(quant_of("mmproj-F16.gguf"), std::string("F16"));
    CHECK_EQ(quant_of("Qwen3.8-27B-MLX-4bit"), std::string("4bit"));
    CHECK_EQ(quant_of("Qwen3-8B-6bit-DWQ"), std::string("6bit"));
    // "Qwen" starts with a Q and "BF16" ends in F16; neither is the answer.
    CHECK(quant_of("Qwen2.5-0.5B-Instruct").empty());
    CHECK_EQ(quant_of("x-BF16.gguf"), std::string("BF16"));
    // A kind of K quant this was not written knowing keeps its last letter.
    CHECK_EQ(quant_of("Qwen3.8-27B-Aggressive-Q8_K_P.gguf"), std::string("Q8_K_P"));
}

TEST(a_draft_head_is_not_offered_but_a_model_with_mtp_layers_is) {
    const std::vector<Option> options = gguf_options("a/b",
        {{"Qwen3.8-27B-Aggressive-FastMTP-32K.gguf", 900, {}}, {"Qwen3.8-27B-Aggressive-Q4_K_P.gguf", 17000, {}},
         {"x-draft.gguf", 50, {}}, {"Qwen3.8-27B-MTP-Q8_0.gguf", 30000, {}}});
    CHECK_EQ(options.size(), std::size_t{2});
    CHECK(named(options, "Q4_K_P") != nullptr);
    CHECK(named(options, "Q8_0") != nullptr);
}

TEST(a_gguf_repository_is_offered_as_its_quantizations) {
    const Detail detail = parse_model(kModel, Format::Gguf);
    CHECK_EQ(detail.listing.id, std::string("unsloth/Qwen3.8-27B-GGUF"));
    CHECK_EQ(detail.listing.base_model, std::string("Qwen/Qwen3.8-27B"));
    // A projector in the repository means it reads pictures, whatever its card.
    CHECK(detail.listing.vision);
    // The importance matrix and the MTP draft head are not things to talk to;
    // the split BF16 is one option of two parts.
    CHECK_EQ(detail.options.size(), std::size_t{4});
    const Option* q4  = named(detail.options, "Q4_0");
    const Option* bf  = named(detail.options, "BF16");
    const Option* ud  = named(detail.options, "UD-Q4_K_XL");
    CHECK(q4 != nullptr);
    CHECK(bf != nullptr);
    CHECK(ud != nullptr);
    if (q4 == nullptr || bf == nullptr) {
        return;
    }
    // Each option takes the F16 projector with it, and costs what it all costs.
    CHECK_EQ(q4->files.size(), std::size_t{2});
    CHECK_EQ(q4->files.back().path, std::string("mmproj-F16.gguf"));
    CHECK_EQ(q4->bytes, std::uint64_t{16056478688ULL + 927607488ULL});
    // The LFS record's size is the file's; its digest is kept, in lower case.
    CHECK_EQ(q4->files.front().sha256, std::string("5f4020d9c59b329aaa082a690743e760411dfbb5c4ccd1ef49fb0fd20a6b6a7c"));
    CHECK(q4->files.back().sha256.empty());
    CHECK_EQ(bf->files.size(), std::size_t{3});
    CHECK_EQ(bf->files[0].path, std::string("BF16/Qwen3.8-27B-BF16-00001-of-00002.gguf"));
    // Smallest first.
    for (std::size_t i = 1; i < detail.options.size(); ++i) {
        CHECK(detail.options[i - 1].bytes <= detail.options[i].bytes);
    }
    // A split set with a part missing is not offered.
    const std::vector<Option> broken = gguf_options("a/b", {{"x-00001-of-00003.gguf", 10, {}}, {"x-00002-of-00003.gguf", 10, {}}});
    CHECK(broken.empty());
}

TEST(an_mlx_repository_is_its_files_without_the_card) {
    const Option option = mlx_option("mlx-community/Qwen3-8B-4bit",
        {{"config.json", 100, {}}, {"model.safetensors", 4000, {}}, {"README.md", 50, {}}, {".gitattributes", 5, {}},
         {"images/banner.png", 900, {}}, {"tokenizer.json", 200, {}}, {"../escape.json", 1, {}}});
    CHECK_EQ(option.name, std::string("4bit"));
    CHECK_EQ(option.files.size(), std::size_t{3});
    CHECK_EQ(option.bytes, std::uint64_t{4300});
}

TEST(a_safetensors_repository_is_the_weights_at_the_top_of_it) {
    // openai/gpt-oss-20b as it is: the model in three parts, and twice more.
    const Detail oss = parse_model(R"({
      "id": "openai/gpt-oss-20b", "tags": ["transformers", "safetensors"],
      "config": {"model_type": "gpt_oss", "quantization_config": {"quant_method": "mxfp4"},
                 "chat_template_jinja": "{% if tools %}<|tool_call|>{% endif %} reasoning_content"},
      "siblings": [
        {"rfilename": ".gitattributes", "size": 1570}, {"rfilename": "LICENSE", "size": 11357},
        {"rfilename": "README.md", "size": 7095}, {"rfilename": "chat_template.jinja", "size": 16738},
        {"rfilename": "config.json", "size": 1806}, {"rfilename": "metal/model.bin", "size": 13750886400},
        {"rfilename": "model-00000-of-00002.safetensors", "size": 4792272488},
        {"rfilename": "model-00001-of-00002.safetensors", "size": 4798702184},
        {"rfilename": "model-00002-of-00002.safetensors", "size": 4170342232},
        {"rfilename": "model.safetensors.index.json", "size": 36355},
        {"rfilename": "original/model.safetensors", "size": 13761300984}, {"rfilename": "tokenizer.json", "size": 27868174}]
    })", Format::Safetensors);
    CHECK_EQ(oss.options.size(), std::size_t{1});
    if (oss.options.empty()) {
        return;
    }
    // Its name does not say how it was rounded off, and its config does.
    CHECK_EQ(oss.options[0].name, std::string("MXFP4"));
    CHECK_EQ(oss.options[0].method, std::string("mxfp4"));
    CHECK_EQ(oss.options[0].files.size(), std::size_t{8});
    CHECK_EQ(oss.options[0].bytes, std::uint64_t{4792272488ULL + 4798702184ULL + 4170342232ULL + 11357 + 16738 + 1806 + 36355 + 27868174});
    CHECK_EQ(oss.listing.architecture, std::string("gpt_oss"));
    CHECK(oss.listing.tools);
    CHECK(oss.listing.reasoning);

    // Mistral keeps the same weights a second time, in a layout of its own.
    // A repository with those alone has them for its weights.
    const std::vector<File> twice{{"consolidated.safetensors", 500, {}}, {"model.safetensors", 400, {}}, {"params.json", 1, {}}};
    CHECK_EQ(folder_option("a/b", twice).bytes, std::uint64_t{401});
    CHECK_EQ(folder_option("a/b", {twice[0], twice[2]}).bytes, std::uint64_t{501});
    // No weights to be had is nothing to download, whatever else is there.
    CHECK(folder_option("a/b", {{"config.json", 5, {}}, {"pytorch_model.bin", 900, {}}}).files.empty());
    CHECK(folder_option("a/b", {{"../model.safetensors", 5, {}}}).files.empty());

    // Not rounded off at all, it is called what it is written in.
    const auto option = [](const char* page, Format format) {
        const Detail detail = parse_model(page, format);
        return detail.options.empty() ? std::string("none") : detail.options.front().name;
    };
    CHECK_EQ(option(R"({"id": "Qwen/Qwen3-0.6B", "config": {"model_type": "qwen3"}, "safetensors": {"parameters": {"BF16": 751632384, "I64": 1}},
                        "siblings": [{"rfilename": "model.safetensors", "size": 9}]})", Format::Safetensors), std::string("BF16"));
    CHECK_EQ(option(R"({"id": "Qwen/Qwen3-8B-GPTQ-Int4", "siblings": [{"rfilename": "model.safetensors", "size": 9}]})",
                    Format::Safetensors), std::string("GPTQ-Int4"));
    // Each is in the format its config.json says, on the hub as on the disk.
    const char* const exl3 = R"({"id": "LatentWanderer/Qwen_Qwen3-0.6B-6.5bpw-h8-exl3",
        "config": {"model_type": "qwen3", "quantization_config": {"quant_method": "exl3"}},
        "siblings": [{"rfilename": "model.safetensors", "size": 9}]})";
    CHECK_EQ(option(exl3, Format::Exl3), std::string("6.5bpw-h8"));
    CHECK_EQ(option(exl3, Format::Safetensors), std::string("none"));
    CHECK_EQ(option(R"({"id": "Qwen/Qwen3-0.6B", "config": {"model_type": "qwen3"}, "siblings": [{"rfilename": "model.safetensors", "size": 9}]})",
                    Format::Exl3), std::string("none"));
}

std::string names_of(const std::vector<Option>& options) {
    std::string out;
    for (const Option& option : options) {
        out += option.name + " ";
    }
    return out;
}

TEST(a_litert_repository_is_offered_as_the_files_a_computer_runs) {
    // As they are: most of what is there is for a telephone's chip.
    CHECK_EQ(names_of(litert_options("litert-community/gemma-4-E2B-it-litert-lm",
                                     {{"README.md", 1, {}}, {"gemma-4-E2B-it-gpu.litertlm", 2387, {}},
                                      {"gemma-4-E2B-it-web.litertlm", 2008, {}}, {"gemma-4-E2B-it.litertlm", 2482, {}},
                                      {"gemma-4-E2B-it_Google_Tensor_G5.litertlm", 3210, {}},
                                      {"gemma-4-E2B-it_NPU_Uncompiled.litertlm", 2610, {}},
                                      {"gemma-4-E2B-it_Qualcomm_QCS8275.litertlm", 2720, {}},
                                      {"gemma-4-E2B-it_coreai_4k.litertlm", 3190, {}},
                                      {"gemma-4-E2B-it_intel_LNL.litertlm", 2960, {}}})),
             std::string("gpu gemma-4-E2B-it "));
    // Called by what sets each apart, in whatever capitals.
    CHECK_EQ(names_of(litert_options("litert-community/Gemma3-1B-IT",
                                     {{"Gemma3-1B-IT_q4_ekv1280_sm8750.litertlm", 690, {}},
                                      {"Gemma3-1B-IT_q4_ekv1280_mt6991.litertlm", 1030, {}},
                                      {"Gemma3-1B-IT_multi-prefill-seq_q4_ekv4096.litertlm", 584, {}},
                                      {"gemma3-1b-it-int4.litertlm", 585, {}}})),
             std::string("multi-prefill-seq_q4_ekv4096 int4 "));
    CHECK_EQ(names_of(litert_options("a/some", {{"model.litertlm", 5, {}}})), std::string("model "));
    // "3.5" and "3.6" are two models and not two kinds of "3".
    CHECK_EQ(names_of(litert_options("a/some", {{"Qwen3.5-2B_int8.litertlm", 5, {}}, {"Qwen3.6-2B_int8.litertlm", 6, {}}})),
             std::string("Qwen3.5-2B_int8 Qwen3.6-2B_int8 "));
    CHECK_EQ(names_of(litert_options("a/some", {{"a/x-int8.litertlm", 5, {}}, {"b/x-int8.litertlm", 6, {}}, {"../y.litertlm", 7, {}}})),
             std::string("x-int8 (a) x-int8 (b) "));

    // Neither is a search's answer that holds no such file, or no model that
    // answers in words.
    const Page page = parse_search(R"([
      {"id": "litert-community/Qwen3-0.6B", "tags": ["litert-lm"], "siblings": [{"rfilename": "Qwen3-0.6B.litertlm"}]},
      {"id": "litert-community/SmolLM-135M-Instruct", "tags": ["litert-lm"], "siblings": [{"rfilename": "SmolLM.task"}]},
      {"id": "litert-community/embeddinggemma-2-740m-litert-lm", "siblings": [{"rfilename": "embeddinggemma-2-740m.litertlm"}]},
      {"id": "litert-community/whisper-tiny", "pipeline_tag": "automatic-speech-recognition", "siblings": [{"rfilename": "x.litertlm"}]},
      {"id": "litert-community/Gemma3-1B-IT-Tensor-NPU", "siblings": [{"rfilename": "x.litertlm"}]},
      {"id": "a/Tinman-merged-GGUF", "tags": ["gguf", "litert-lm"], "siblings": [{"rfilename": "x.gguf"}]}
    ])", "", Format::LiteRt);
    CHECK_EQ(page.listings.size(), std::size_t{1});
    CHECK(!page.listings.empty() && page.listings.front().name == "Qwen3-0.6B");
}

TEST(an_openvino_repository_is_the_model_and_its_tokenizer) {
    std::vector<File> files{{".gitattributes", 1, {}}, {"README.md", 5, {}}, {"chat_template.jinja", 1, {}},
                            {"config.json", 1, {}}, {"openvino_detokenizer.bin", 1, {}}, {"openvino_detokenizer.xml", 1, {}},
                            {"openvino_model.bin", 2000, {}}, {"openvino_model.xml", 2, {}}, {"openvino_tokenizer.bin", 3, {}},
                            {"pytorch_model.bin", 4000, {}}, {"unet/openvino_model.bin", 900, {}}};
    // Without its tokenizer OpenVINO does not run it.
    CHECK(openvino_option("a/old-int8-ov", files).files.empty());
    files.push_back({"openvino_tokenizer.xml", 1, {}});
    const Option qwen = openvino_option("OpenVINO/Qwen3-8B-int4-cw-ov", files);
    CHECK_EQ(qwen.name, std::string("int4-cw"));
    CHECK_EQ(qwen.bytes, std::uint64_t{2010});
    CHECK_EQ(qwen.files.size(), std::size_t{8});
    CHECK_EQ(openvino_option("a/llama-3.1-8B-openvinoint4", files).name, std::string("default"));
    CHECK_EQ(parse_search(R"([{"id": "a/old-int8-ov", "siblings": [{"rfilename": "openvino_model.xml"}]},
                              {"id": "OpenVINO/x-int4-ov", "siblings": [{"rfilename": "openvino_language_model.xml"},
                                                                       {"rfilename": "openvino_tokenizer.xml"}]}])",
                          "", Format::OpenVino).listings.size(), std::size_t{1});
}

TEST(a_name_says_what_model_it_is_and_how_it_was_rounded_off) {
    const auto split = [](const char* name) {
        const auto [base, quant] = split_quant(name);
        return base + "|" + quant;
    };
    CHECK_EQ(split("Qwen3-8B"), std::string("Qwen3-8B|"));
    CHECK_EQ(split("Qwen3-8B-FP8"), std::string("Qwen3-8B|FP8"));
    CHECK_EQ(split("Qwen2.5-7B-Instruct-GPTQ-Int4"), std::string("Qwen2.5-7B-Instruct|GPTQ-Int4"));
    CHECK_EQ(split("Qwen3-8B-unsloth-bnb-4bit"), std::string("Qwen3-8B|unsloth-bnb-4bit"));
    CHECK_EQ(split("Qwen3-0.6B-quantized.w4a16"), std::string("Qwen3-0.6B|quantized.w4a16"));
    CHECK_EQ(split("Qwen3-8B-int4-cw-ov"), std::string("Qwen3-8B|int4-cw-ov"));
    CHECK_EQ(split("Phi-3-mini-4k-instruct-ov-int8"), std::string("Phi-3-mini-4k-instruct|ov-int8"));
    CHECK_EQ(split("fp8"), std::string("fp8|"));
    CHECK_EQ(split(""), std::string("|"));
}

TEST(an_exl3_repository_keeps_each_size_on_a_branch) {
    CHECK_EQ(branches_url("turboderp/Qwen3-8B-exl3"), std::string("https://huggingface.co/api/models/turboderp/Qwen3-8B-exl3/refs"));
    const std::vector<std::string> names = parse_branches(
        R"({"tags": [], "branches": [{"name": "main", "ref": "refs/heads/main"}, {"name": "8.0bpw_H8"}, {"name": "4.0bpw"}, {}, 7], "converts": []})");
    CHECK_EQ(names.size(), std::size_t{2});
    CHECK(!names.empty() && names[0] == "8.0bpw_H8");
    CHECK(parse_branches("not json").empty());
    CHECK(parse_branches("[]").empty());
    // Asked for, fetched from and kept each by itself.
    CHECK_EQ(model_url("a/b", "4.0bpw"), std::string("https://huggingface.co/api/models/a/b/revision/4.0bpw?blobs=true"));
    CHECK_EQ(model_url("a/b"), std::string("https://huggingface.co/api/models/a/b?blobs=true"));
    CHECK_EQ(file_url("a/b", "model.safetensors", "h6/4.0bpw"),
             std::string("https://huggingface.co/a/b/resolve/h6%2F4.0bpw/model.safetensors"));
    const std::filesystem::path models = "/m";
    CHECK(destination(models, "a/b-exl3", "4.0bpw") == models / "a" / "b-exl3-4.0bpw");
    CHECK(destination(models, "a/b-exl3", "../h6") == models / "a" / "b-exl3-.._h6");
}

TEST(what_cannot_be_divided_has_to_fit_on_one_card) {
    // 12, 16 and 12 GB: a model of 20 fits on all of them and on none.
    const Machine workstation{39 * kGiB, 46 * kGiB, 3, false, 15 * kGiB};
    const Runs    whole{false, true};
    CHECK(fit(20 * kGiB, Format::Safetensors, workstation) == Fit::Gpu);
    CHECK(fit(20 * kGiB, Format::Safetensors, workstation, whole) == Fit::TooLarge);
    CHECK(fit(12 * kGiB, Format::Safetensors, workstation, whole) == Fit::Gpu);
    CHECK(fit(20 * kGiB, Format::Safetensors, workstation, Runs{false, false}) == Fit::Cpu);
    const Machine no_gpu{0, 32 * kGiB, 0, false, 0};
    CHECK(fit(4 * kGiB, Format::Safetensors, no_gpu, whole) == Fit::TooLarge);
    CHECK(fit(4 * kGiB, Format::Safetensors, no_gpu) == Fit::Cpu);
}

TEST(what_will_run_here_is_said_from_the_cards_and_the_memory) {
    const Machine workstation{40 * kGiB, 46 * kGiB, 3, false};
    CHECK(fit(16 * kGiB, Format::Gguf, workstation) == Fit::Gpu);
    CHECK(fit(50 * kGiB, Format::Gguf, workstation) == Fit::Partial);
    CHECK(fit(120 * kGiB, Format::Gguf, workstation) == Fit::TooLarge);
    CHECK(fit(4 * kGiB, Format::Mlx, workstation) == Fit::MacOnly);

    const Machine no_gpu{0, 32 * kGiB, 0, false};
    CHECK(fit(8 * kGiB, Format::Gguf, no_gpu) == Fit::Cpu);
    CHECK(fit(40 * kGiB, Format::Gguf, no_gpu) == Fit::TooLarge);

    const Machine mac{18 * kGiB, 24 * kGiB, 1, true};
    CHECK(fit(8 * kGiB, Format::Mlx, mac) == Fit::Gpu);
    CHECK(fit(30 * kGiB, Format::Mlx, mac) == Fit::TooLarge);
}

TEST(a_download_lands_where_the_catalog_looks) {
    const std::filesystem::path models = "/m";
    CHECK(destination(models, "unsloth/Qwen3-8B-GGUF") == models / "unsloth" / "Qwen3-8B-GGUF");
    CHECK(destination(models, "../..") == models / "_" / "_");
    const std::filesystem::path folder = models / "a" / "b";
    // A split set's parts sit together, out of the folder they came in.
    CHECK(landing(folder, {"BF16/x-00001-of-00002.gguf", 1, {}}, Format::Gguf) == folder / "x-00001-of-00002.gguf");
    CHECK(landing(folder, {"old/x_int8.litertlm", 1, {}}, Format::LiteRt) == folder / "x_int8.litertlm");
    CHECK(landing(folder, {"sub/config.json", 1, {}}, Format::Mlx) == folder / "sub" / "config.json");
    CHECK(landing(folder, {"../../etc/passwd", 1, {}}, Format::Mlx) == folder / "passwd");
    CHECK_EQ(file_url("a/b", "dir/my file.gguf"),
             std::string("https://huggingface.co/a/b/resolve/main/dir/my%20file.gguf"));
    // A next page is only ever the hub's.
    Page page;
    std::string error;
    CHECK(!search("https://example.com/api/models?x", page, error));
}

TEST(a_download_carries_on_from_where_it_stopped) {
    std::string why;
    if (!crucible::util::http::available(why)) {
        std::printf("      (no curl; skipped)\n");
        return;
    }
    TempDir dir;
    const std::filesystem::path source = dir.path() / "source.bin";
    std::string bytes(300000, '\0');
    for (std::size_t i = 0; i < bytes.size(); ++i) {
        bytes[i] = static_cast<char>(i % 251);
    }
    { std::ofstream out(source, std::ios::binary); out << bytes; }
    // The first third already fetched, from a try that stopped.
    const std::filesystem::path to = dir.path() / "models" / "a" / "model.gguf";
    std::filesystem::create_directories(to.parent_path());
    { std::ofstream out(to.string() + ".part", std::ios::binary); out << bytes.substr(0, 100000); }

    const std::string url = "file://" + source.generic_string();
    std::uint64_t     seen = 0;
    std::string       error;
    crucible::util::Sha256 digest;
    digest.update(bytes);
    const std::string sum = digest.hex();
    const bool fetched = fetch(url, to, bytes.size(), sum, [&seen](std::uint64_t n) { seen = n; },
                               [] { return false; }, error);
    CHECK(fetched);
    if (!fetched) {
        std::printf("      %s\n", error.c_str());
        return;
    }
    std::ifstream in(to, std::ios::binary);
    const std::string got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(got == bytes);
    CHECK_EQ(seen, std::uint64_t{bytes.size()});
    CHECK(!std::filesystem::exists(to.string() + ".part"));

    // Already here and whole: left alone, nothing fetched.
    CHECK(fetch("file:///nowhere/at/all", to, bytes.size(), sum, [](std::uint64_t) {}, [] { return false; }, error));

    // A part file that came out the wrong size is said to be cut short.
    const std::filesystem::path short_one = dir.path() / "models" / "a" / "short.gguf";
    CHECK(!fetch(url, short_one, bytes.size() + 10, "", [](std::uint64_t) {}, [] { return false; }, error));
    CHECK(error.find("cut short") != std::string::npos);

    // A part file from some other file, carried on from, comes out the right
    // size and the wrong bytes: the checksum is what tells, and it goes.
    const std::filesystem::path spliced = dir.path() / "models" / "a" / "spliced.gguf";
    { std::ofstream out(spliced.string() + ".part", std::ios::binary); out << std::string(100000, 'x'); }
    CHECK(!fetch(url, spliced, bytes.size(), sum, [](std::uint64_t) {}, [] { return false; }, error));
    CHECK(error.find("checksum") != std::string::npos);
    CHECK(!std::filesystem::exists(spliced.string() + ".part"));
    CHECK(!std::filesystem::exists(spliced));
}

namespace {

// Two of the hub's real files, as it described them on 2026-10-26: a model in
// one file, and the first of a split set's two parts.
const char* const kMxfp4  = "27cd6c432c7672cb812a92f611cf3ba7bbc35928262bb1e1253ff4ee6ae35901";
const char* const kFirst  = "b1d7474caa92717b8a7f75e3c1d1006eb40f3bd3591522e5a2b095f36b12757d";
const char* const kSecond = "b7cc4f7dd8dfd252900d79ab462abc0ad4bf06e4bcf0e59e491b6625bfee36e6";
constexpr std::uint64_t kMxfp4Bytes = 12109566624ULL;
constexpr std::uint64_t kSetBytes   = 49630904192ULL + 13137819360ULL;

const char* const kRepository = R"({
  "_id": "688dec3ebc727e7a313790d8", "id": "ggml-org/gpt-oss-20b-GGUF", "private": false, "gated": false,
  "disabled": false,
  "siblings": [
    {"rfilename": "README.md", "blobId": "e095fd94747f223e24e89440617c71099e0b98b3", "size": 501},
    {"rfilename": "gpt-oss-20b-MXFP4.gguf", "blobId": "deda3c25c5da45a23db1c5d52a49e6c509da659b", "size": 12109566624,
     "lfs": {"sha256": "27cd6c432c7672cb812a92f611cf3ba7bbc35928262bb1e1253ff4ee6ae35901", "size": 12109566624,
             "pointerSize": 136}},
    {"rfilename": "Q4_K_M/gpt-oss-120b-Q4_K_M-00001-of-00002.gguf", "size": 49630904192,
     "lfs": {"sha256": "b1d7474caa92717b8a7f75e3c1d1006eb40f3bd3591522e5a2b095f36b12757d", "size": 49630904192}},
    {"rfilename": "Q4_K_M/gpt-oss-120b-Q4_K_M-00002-of-00002.gguf", "size": 13137819360,
     "lfs": {"sha256": "b7cc4f7dd8dfd252900d79ab462abc0ad4bf06e4bcf0e59e491b6625bfee36e6", "size": 13137819360}}
  ]
})";

}  // namespace

TEST(a_model_file_is_found_on_the_hub_by_its_hash_and_size) {
    const Repository repo = parse_repository(kRepository);
    CHECK_EQ(repo.id, std::string("ggml-org/gpt-oss-20b-GGUF"));
    CHECK(repo.open);
    CHECK_EQ(repo.files.size(), std::size_t{4});
    // The name it has there, whatever it is called here.
    CHECK_EQ(matching_file(repo.files, kMxfp4, kMxfp4Bytes, "renamed.gguf"), std::string("gpt-oss-20b-MXFP4.gguf"));
    CHECK(matching_file(repo.files, kMxfp4, kMxfp4Bytes - 1, "").empty());
    CHECK(matching_file(repo.files, std::string(64, '0'), kMxfp4Bytes, "").empty());
    // A split set is hashed from its first part and is the size of all of them.
    CHECK_EQ(matching_file(repo.files, kFirst, kSetBytes, ""), std::string("gpt-oss-120b-Q4_K_M-00001-of-00002.gguf"));
    CHECK(matching_file(repo.files, kFirst, 49630904192ULL, "").empty());
    CHECK(matching_file(repo.files, kSecond, 13137819360ULL, "").empty());
    std::vector<File> short_set(repo.files.begin(), repo.files.end() - 1);
    CHECK(matching_file(short_set, kFirst, kSetBytes, "").empty());
    // Two copies of one file: the one named as it is here, else the first.
    const std::vector<File> twice{{"a/x.gguf", 10, kMxfp4}, {"b/y.gguf", 10, kMxfp4}};
    CHECK_EQ(matching_file(twice, kMxfp4, 10, "y.gguf"), std::string("y.gguf"));
    CHECK_EQ(matching_file(twice, kMxfp4, 10, "z.gguf"), std::string("x.gguf"));
    // Only a GGUF is a model, and only one kept in LFS has a hash to compare.
    CHECK(matching_file({{"x.bin", 10, kMxfp4}}, kMxfp4, 10, "").empty());
    CHECK(matching_file({{"x.gguf", 10, {}}}, "", 10, "").empty());

    // Private or disabled is not open to anybody; a refusal is no repository.
    CHECK(!parse_repository(R"({"id": "a/b", "private": true, "siblings": []})").open);
    CHECK(!parse_repository(R"({"id": "a/b", "disabled": true, "siblings": []})").open);
    CHECK(parse_repository(R"({"id": "a/b", "gated": "manual", "siblings": []})").open);
    CHECK(parse_repository(R"({"error": "Invalid username or password."})").id.empty());
    CHECK(parse_repository("not json").id.empty());
    CHECK_EQ(repository_url("ggml-org/gpt-oss-20b-GGUF"),
             std::string("https://huggingface.co/api/models/ggml-org/gpt-oss-20b-GGUF"
                         "?blobs=true&expand%5B%5D=siblings&expand%5B%5D=private&expand%5B%5D=disabled"));
    // A folder's name can hold anything, and goes in the address as a name.
    CHECK(repository_url("my models/a?b=c").find("/api/models/my%20models/a%3Fb%3Dc?blobs") != std::string::npos);
}

TEST(a_model_file_is_searched_for_by_the_name_of_its_model) {
    CHECK_EQ(search_name("gpt-oss-20b-MXFP4.gguf"), std::string("gpt-oss-20b"));
    CHECK_EQ(search_name("Qwen3.8-27B-UD-Q4_K_XL.gguf"), std::string("Qwen3.8-27B"));
    CHECK_EQ(search_name("gpt-oss-120b-Q4_K_M-00001-of-00002.gguf"), std::string("gpt-oss-120b"));
    CHECK_EQ(search_name("openai_gpt-oss-20b-Q4_K_M.gguf"), std::string("openai_gpt-oss-20b"));
    CHECK_EQ(search_name("model.IQ2_XXS.gguf"), std::string("model"));
    CHECK_EQ(search_name("tiny-00001-of-00003.gguf"), std::string("tiny"));
    CHECK_EQ(search_name("tiny.gguf"), std::string("tiny"));
}

TEST(a_model_file_is_found_public_when_asked_for_real) {
    if (std::getenv("CRUCIBLE_LIVE_HUB") == nullptr) {
        return;   // the network, only when asked for
    }
    Found       found;
    std::string error;
    // In the repository its folder is named for.
    CHECK(find_public("ggml-org/gpt-oss-20b-GGUF", "gpt-oss-20b-MXFP4.gguf", kMxfp4, kMxfp4Bytes, found, error));
    CHECK_EQ(found.repo, std::string("ggml-org/gpt-oss-20b-GGUF"));
    CHECK_EQ(found.file, std::string("gpt-oss-20b-MXFP4.gguf"));
    // In other capitals, the hub's own spelling comes back.
    CHECK(find_public("GGML-ORG/gpt-oss-20b-gguf", "gpt-oss-20b-MXFP4.gguf", kMxfp4, kMxfp4Bytes, found, error));
    CHECK_EQ(found.repo, std::string("ggml-org/gpt-oss-20b-GGUF"));
    // With no folder to go by, a search by its name: any public copy will do.
    CHECK(find_public("", "gpt-oss-20b-MXFP4.gguf", kMxfp4, kMxfp4Bytes, found, error));
    CHECK_EQ(found.file, std::string("gpt-oss-20b-MXFP4.gguf"));
    CHECK(!found.repo.empty());
    // A split set, by its first part.
    CHECK(find_public("", "gpt-oss-120b-Q4_K_M-00001-of-00002.gguf", kFirst, kSetBytes, found, error));
    CHECK_EQ(found.repo, std::string("unsloth/gpt-oss-120b-GGUF"));
    // A file nobody published is found nowhere, and that is no error.
    CHECK(find_public("nobody-xyz-123/nothing-here-456", "gpt-oss-20b-MXFP4.gguf", std::string(64, '0'), 1, found,
                      error));
    CHECK(found.repo.empty());
    if (!error.empty()) {
        std::printf("      %s\n", error.c_str());
    }
}

TEST(the_hub_answers_when_asked_for_real) {
    if (std::getenv("CRUCIBLE_LIVE_HUB") == nullptr) {
        return;   // the network, only when asked for
    }
    Page        page;
    std::string error;
    CHECK(search(search_url("qwen", Format::Gguf, Sort::Downloads, 5), page, error));
    CHECK(!page.listings.empty());
    CHECK(!page.next.empty());
    Detail detail;
    CHECK(model("unsloth/Qwen3-0.6B-GGUF", Format::Gguf, detail, error));
    CHECK(!detail.options.empty());
    for (const Format format : {Format::Safetensors, Format::Exl3}) {
        CHECK(search(search_url("qwen3", format, Sort::Best, 40), page, error));
        std::printf("      %zu in %s, next %s\n", page.listings.size(), std::string(format_id(format)).c_str(), page.next.c_str());
        CHECK(page.listings.size() > 10);
        Page after;
        CHECK(search(page.next, after, error));
        CHECK(!after.listings.empty());
    }
    for (const auto& [id, format] : {std::pair("Qwen/Qwen3-0.6B", Format::Safetensors), std::pair("Qwen/Qwen3-0.6B-FP8", Format::Safetensors),
                                     std::pair("turboderp/Qwen3-8B-exl3", Format::Exl3), std::pair("mlx-community/Qwen3-0.6B-4bit", Format::Mlx)}) {
        const auto start = std::chrono::steady_clock::now();
        CHECK(model(id, format, detail, error));
        std::printf("      %s in %lld ms: %s, %.1fB, tools %d, reasoning %d\n", id,
                    static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count()),
                    detail.listing.architecture.c_str(), detail.listing.params_b, detail.listing.tools, detail.listing.reasoning);
        CHECK(detail.options.size() > 1);
        for (const Option& option : detail.options) {
            std::printf("        %s: %s%s%s, %zu files, %llu, %s\n", option.name.c_str(), option.repo.c_str(), option.revision.empty() ? "" : "@",
                        option.revision.c_str(), option.files.size(), static_cast<unsigned long long>(option.bytes), option.method.c_str());
        }
    }
    if (!error.empty()) {
        std::printf("      %s\n", error.c_str());
    }
}

// --- logos ---------------------------------------------------------------------
//
// Beside each repository, the picture of whose model it is, fetched once per
// owner and kept on disk. See market/logos.hpp.

namespace {

/// Bytes that start the way each kind of picture does, `size` of them.
std::string picture(const char* kind, std::size_t size) {
    std::string out = std::string(kind) == "png"  ? std::string("\x89" "PNG\r\n\x1a\n", 8)
                    : std::string(kind) == "jpeg" ? std::string("\xFF\xD8\xFF\xE0")
                    : std::string(kind) == "gif"  ? std::string("GIF89a")
                                                  : std::string("RIFF\x10\0\0\0WEBPVP8 ", 16);
    out.resize(size, 'x');
    return out;
}

/// Make a kept file `days` old, as if it had been fetched then.
void age(const std::filesystem::path& file, int days) {
    std::filesystem::last_write_time(file, std::filesystem::file_time_type::clock::now() - std::chrono::hours(24 * days));
}

/// No curl to be found while it lives: what a machine that cannot reach the
/// hub looks like to the code that would ask it.
class NoCurl {
public:
    NoCurl() {
        if (const char* path = std::getenv("PATH"); path != nullptr) {
            path_ = path;
            had_  = true;
        }
        set_env("PATH", "");
    }
    ~NoCurl() {
        if (had_) {
            set_env("PATH", path_);
        } else {
            unset_env("PATH");
        }
    }
    NoCurl(const NoCurl&)            = delete;
    NoCurl& operator=(const NoCurl&) = delete;

private:
    std::string path_;
    bool        had_ = false;
};

}  // namespace

TEST(a_repository_shows_the_logo_of_whose_model_it_is) {
    // A GGUF of somebody else's model: theirs, as its card says.
    CHECK_EQ(logo_owner("unsloth/Qwen3.8-27B-GGUF", "Qwen/Qwen3.8-27B"), std::string("Qwen"));
    // Its own owner's, when the card names no base model or one with no owner.
    CHECK_EQ(logo_owner("bartowski/Original-7B-GGUF", ""), std::string("bartowski"));
    CHECK_EQ(logo_owner("someone/gpt2-GGUF", "gpt2"), std::string("someone"));
    // Nothing that could leave an address or a folder is a name.
    CHECK_EQ(logo_owner("someone/x", "../../etc/passwd"), std::string("someone"));
    CHECK_EQ(logo_owner("someone/x", "a b/c"), std::string("someone"));
    CHECK(logo_owner("no-slash", "").empty());
    CHECK(logo_owner("../x", "..").empty());

    // The card says what it was made from, and the hub repeats that as a tag,
    // and again with how it was made, for each repository it knows. The tag,
    // in the hub's own capitals, is believed first; the card when there is
    // none, as for a base model spelled in other capitals or since deleted.
    const Page page = parse_search(R"([
      {"id": "unsloth/Qwen3.8-27B-GGUF", "cardData": {"base_model": "qwen/qwen3.8-27b"},
       "tags": ["gguf", "base_model:quantized:Qwen/Qwen3.8-27B", "base_model:Qwen/Qwen3.8-27B"]},
      {"id": "HauhauCS/Gemma-4-E4B-Uncensored-GGUF", "cardData": {"base_model": "google/gemma-4-e4b-it"},
       "tags": ["gguf"]},
      {"id": "ttindall/Defiance-GGUF", "cardData": {"base_model": ["gone/Deleted", "DavidAU/Brilliance"]},
       "tags": ["base_model:DavidAU/Brilliance", "base_model:quantized:DavidAU/Brilliance"]},
      {"id": "a/Merged-GGUF", "tags": ["base_model:merge:A/one", "base_model:A/one", "base_model:B/two"]},
      {"id": "b/Original", "cardData": {"license": "mit"}, "tags": ["gguf"]}])", "");
    CHECK_EQ(page.listings.size(), std::size_t{5});
    if (page.listings.size() == 5) {
        CHECK_EQ(page.listings[0].base_model, std::string("Qwen/Qwen3.8-27B"));
        CHECK_EQ(page.listings[1].base_model, std::string("google/gemma-4-e4b-it"));
        CHECK_EQ(logo_owner(page.listings[1].id, page.listings[1].base_model), std::string("google"));
        CHECK_EQ(page.listings[2].base_model, std::string("DavidAU/Brilliance"));
        CHECK_EQ(page.listings[3].base_model, std::string("A/one"));
        CHECK(page.listings[4].base_model.empty());
    }
    // A repository's own page, with only its card to go by.
    CHECK_EQ(parse_model(kModel, Format::Gguf).listing.base_model, std::string("Qwen/Qwen3.8-27B"));
}

TEST(a_repository_whose_card_names_a_picture_of_its_own_shows_that) {
    // A file of the repository, where the hub serves it, each part of its
    // name written as an address writes it.
    CHECK_EQ(thumbnail_url("dealignai/Bonsai-GGUF", "dealign_mascot.png"),
             std::string("https://huggingface.co/dealignai/Bonsai-GGUF/resolve/main/dealign_mascot.png"));
    CHECK_EQ(thumbnail_url("a/b", " ./images/my card+1.png\n"),
             std::string("https://huggingface.co/a/b/resolve/main/images/my%20card%2B1.png"));
    CHECK_EQ(thumbnail_url("a/b", "/thumb.png"), std::string("https://huggingface.co/a/b/resolve/main/thumb.png"));
    // An address of the hub's own, over https whatever it says.
    CHECK_EQ(thumbnail_url("a/b", "https://cdn-uploads.huggingface.co/production/uploads/68851b/asvt.png"),
             std::string("https://cdn-uploads.huggingface.co/production/uploads/68851b/asvt.png"));
    CHECK_EQ(thumbnail_url("a/b", "HTTP://huggingface.co/front/thumbnails/microsoft.png"),
             std::string("https://huggingface.co/front/thumbnails/microsoft.png"));
    CHECK_EQ(thumbnail_url("a/b", "https://us.aws.cdn.hf.co/x.png"), std::string("https://us.aws.cdn.hf.co/x.png"));
    // Another server's is never asked for, however it is dressed up.
    CHECK(thumbnail_url("a/b", "https://spacebunnyalpha.com/assets/hero.webp").empty());
    CHECK(thumbnail_url("a/b", "https://huggingface.co.example.com/x.png").empty());
    CHECK(thumbnail_url("a/b", "https://huggingface.co@example.com/x.png").empty());
    CHECK(thumbnail_url("a/b", "https://evilhuggingface.co/x.png").empty());
    CHECK(thumbnail_url("a/b", "https://huggingface.co:8443/x.png").empty());
    CHECK(thumbnail_url("a/b", "https://huggingface.co").empty());
    CHECK(thumbnail_url("a/b", "https://huggingface.co/x y.png").empty());
    CHECK(thumbnail_url("a/b", "ftp://huggingface.co/x.png").empty());
    CHECK(thumbnail_url("a/b", "data:image/png;base64,iVBORw0KGgo=").empty());
    // Nor anything outside the repository, nor anything for no repository.
    CHECK(thumbnail_url("a/b", "../../etc/passwd").empty());
    CHECK(thumbnail_url("a/b", "images/../../x.png").empty());
    CHECK(thumbnail_url("a/b", "images\\x.png").empty());
    CHECK(thumbnail_url("a/b", "   ").empty());
    CHECK(thumbnail_url("../x", "x.png").empty());
    // Nor one longer written out than an address that is kept.
    CHECK(thumbnail_url("a/b", std::string(900, '+') + ".png").empty());
    CHECK(!thumbnail_url("a/b", std::string(500, '+') + ".png").empty());

    // The card's own word for it, read with the rest of a search; such a
    // repository is known by its own id, and one without by its owner's.
    const Page page = parse_search(R"([
      {"id": "dealignai/Bonsai-GGUF", "cardData": {"base_model": "Qwen/Qwen3.8-27B", "thumbnail": "dealign_mascot.png"}},
      {"id": "s/Elsewhere-GGUF", "cardData": {"base_model": "Qwen/Qwen3.8-27B", "thumbnail": "https://example.com/a.png"}},
      {"id": "t/Odd-GGUF", "cardData": {"thumbnail": ["a.png"]}},
      {"id": "u/Plain-GGUF", "cardData": {"base_model": "google/gemma-4-e4b-it"}}])", "");
    CHECK_EQ(page.listings.size(), std::size_t{4});
    if (page.listings.size() == 4) {
        CHECK_EQ(page.listings[0].thumbnail, std::string("dealign_mascot.png"));
        CHECK_EQ(logo_key(page.listings[0]), std::string("dealignai/Bonsai-GGUF"));
        CHECK_EQ(logo_key(page.listings[1]), std::string("Qwen"));
        CHECK(page.listings[2].thumbnail.empty());
        CHECK_EQ(logo_key(page.listings[2]), std::string("t"));
        CHECK_EQ(logo_key(page.listings[3]), std::string("google"));
    }
}

TEST(a_logo_is_a_picture_by_its_first_bytes_and_nothing_else) {
    CHECK_EQ(std::string(picture_type(picture("png", 40))), std::string("image/png"));
    CHECK_EQ(std::string(picture_type(picture("jpeg", 40))), std::string("image/jpeg"));
    CHECK_EQ(std::string(picture_type(picture("gif", 40))), std::string("image/gif"));
    CHECK_EQ(std::string(picture_type(picture("webp", 40))), std::string("image/webp"));
    // The pattern the hub draws for a user who never chose a picture is SVG,
    // and an error is JSON: neither is a logo.
    CHECK(picture_type("<svg viewBox=\"0 0 80 80\" xmlns=\"http://www.w3.org/2000/svg\"></svg>").empty());
    CHECK(picture_type(R"({"error":"Sorry, we can't find the page you are looking for."})").empty());
    CHECK(picture_type(std::string("RIFF\x10\0\0\0WAVEfmt ", 16)).empty());
    CHECK(picture_type(picture("png", 40).substr(0, 5)).empty());
    CHECK(picture_type("").empty());
    // Where the hub sends the asker on to an organization's picture or a user's.
    CHECK_EQ(avatar_url("Qwen", false), std::string("https://huggingface.co/api/organizations/Qwen/avatar?redirect=true"));
    CHECK_EQ(avatar_url("bartowski", true), std::string("https://huggingface.co/api/users/bartowski/avatar?redirect=true"));
}

TEST(logos_are_kept_until_they_are_old_or_crowded_out) {
    TempDir                     dir;
    const std::filesystem::path folder = dir.path() / "logos";
    Logo                        out;
    bool                        fresh = true;
    // Nothing kept is not "none".
    CHECK(!kept_logo(folder, "Qwen", out, fresh));

    keep_logo(folder, {"Qwen", "image/webp", picture("webp", 3000)});
    // The hub's names are the same in any capitals.
    CHECK(kept_logo(folder, "qwen", out, fresh));
    CHECK(fresh);
    CHECK_EQ(out.mime, std::string("image/webp"));
    CHECK_EQ(out.bytes.size(), std::size_t{3000});
    // An owner with no picture is kept as that, so the hub is not asked again.
    keep_logo(folder, {"mradermacher", "", ""});
    CHECK(kept_logo(folder, "mradermacher", out, fresh));
    CHECK(fresh);
    CHECK(out.mime.empty());

    // A picture is asked for again after a month, and "none" after a week;
    // until it is, and if the hub cannot be reached, the old one is there.
    age(folder / "logo-qwen", 20);
    CHECK(kept_logo(folder, "Qwen", out, fresh) && fresh);
    age(folder / "logo-qwen", 31);
    CHECK(kept_logo(folder, "Qwen", out, fresh) && !fresh);
    CHECK_EQ(out.mime, std::string("image/webp"));
    age(folder / "logo-mradermacher", 8);
    CHECK(kept_logo(folder, "mradermacher", out, fresh) && !fresh);

    // Only pictures are kept, and a file that is not one is not believed.
    keep_logo(folder, {"drawn", "image/svg+xml", "<svg/>"});
    CHECK(!kept_logo(folder, "drawn", out, fresh));
    { std::ofstream half(folder / "logo-broken", std::ios::binary); half << "half a png"; }
    CHECK(!kept_logo(folder, "broken", out, fresh));
    // A name the hub could not have never becomes a file, here or anywhere.
    const auto files = [&folder] {
        return std::distance(std::filesystem::directory_iterator(folder), std::filesystem::directory_iterator());
    };
    const auto before = files();
    keep_logo(folder, {"../escaped", "image/png", picture("png", 100)});
    CHECK_EQ(files(), before);
    CHECK(!std::filesystem::exists(dir.path() / "escaped"));

    // Past a few megabytes the ones fetched longest ago go, and the folder
    // stays under its limit with the newest in it.
    for (int i = 0; i < 40; ++i) {
        const std::string owner = "owner" + std::to_string(i);
        keep_logo(folder, {owner, "image/png", picture("png", 1000 * 1024)});
        age(folder / ("logo-" + owner), 60 - i);
    }
    std::uintmax_t total = 0;
    for (const auto& entry : std::filesystem::directory_iterator(folder)) {
        total += entry.file_size();
        // Nothing half written is left behind.
        CHECK(entry.path().extension() != ".part");
    }
    CHECK(total <= 32u * 1024 * 1024);
    CHECK(!std::filesystem::exists(folder / "logo-owner0"));
    CHECK(kept_logo(folder, "owner39", out, fresh));
}

TEST(a_logo_asked_for_by_a_repositorys_id_needs_nothing_from_the_hub_once_kept) {
    TempDir              dir;
    const ScopedDataHome home(dir.path());
    // What a search said: whose logo each repository has.
    Listing gguf;
    gguf.id         = "unsloth/Qwen3.8-27B-GGUF";
    gguf.base_model = "Qwen/Qwen3.8-27B";
    Listing own;
    own.id = "bartowski/Original-GGUF";
    remember_logos({gguf, own});
    CHECK_EQ(remembered_owner("UNSLOTH/qwen3.8-27b-gguf"), std::string("Qwen"));
    CHECK_EQ(remembered_owner("bartowski/Original-GGUF"), std::string("bartowski"));
    CHECK(remembered_owner("never/seen").empty());
    // Kept on disk too, for the next time Crucible starts.
    CHECK(std::filesystem::exists(logos_dir() / "owners.json"));

    // Kept, the logo is the kept picture.
    keep_logo(logos_dir(), {"Qwen", "image/png", picture("png", 500)});
    Logo        out;
    std::string error;
    CHECK(logo("unsloth/Qwen3.8-27B-GGUF", out, error));
    CHECK_EQ(out.owner, std::string("Qwen"));
    CHECK_EQ(out.mime, std::string("image/png"));
    CHECK_EQ(out.bytes.size(), std::size_t{500});
    // Not a repository's id: refused before anything is asked.
    CHECK(!logo("../../etc", out, error));
    CHECK(!logo("", out, error));

    // A repository whose card names a picture of its own: that, and not the
    // owner's. It is kept under its address, so a copy whose card names the
    // same picture, as a copy's card most often does, has the one kept.
    const std::string address = "https://huggingface.co/dealignai/Bonsai-GGUF/resolve/main/dealign_mascot.png";
    Listing           mascot;
    mascot.id         = "dealignai/Bonsai-GGUF";
    mascot.base_model = "Qwen/Qwen3.8-27B";
    mascot.thumbnail  = "dealign_mascot.png";
    Listing copy;
    copy.id         = "someone/Bonsai-copy-GGUF";
    copy.base_model = "dealignai/Bonsai";
    copy.thumbnail  = address;
    Listing big;
    big.id         = "someone/Big-Picture-GGUF";
    big.base_model = "Qwen/Qwen3.8-27B";
    big.thumbnail  = "https://cdn-uploads.huggingface.co/production/uploads/a/b.png";
    remember_logos({mascot, copy, big});
    CHECK_EQ(remembered_owner(mascot.id), std::string("Qwen"));
    CHECK_EQ(remembered_thumbnail("DEALIGNAI/bonsai-gguf"), address);
    CHECK_EQ(remembered_thumbnail(copy.id), address);
    CHECK(remembered_thumbnail("unsloth/Qwen3.8-27B-GGUF").empty());
    const auto pictures = [] {
        std::vector<std::filesystem::path> found;
        for (const auto& entry : std::filesystem::directory_iterator(logos_dir())) {
            if (entry.path().filename().string().rfind("logo-~", 0) == 0) {
                found.push_back(entry.path());
            }
        }
        return found;
    };
    keep_logo(logos_dir(), {address, "image/png", picture("png", 700)});
    CHECK_EQ(pictures().size(), std::size_t{1});
    CHECK(logo(mascot.id, out, error));
    CHECK_EQ(out.owner, std::string("dealignai/Bonsai-GGUF"));
    CHECK_EQ(out.bytes.size(), std::size_t{700});
    CHECK(logo(copy.id, out, error));
    CHECK_EQ(out.owner, std::string("someone/Bonsai-copy-GGUF"));
    CHECK_EQ(out.bytes.size(), std::size_t{700});
    CHECK_EQ(pictures().size(), std::size_t{1});
    const std::filesystem::path kept_picture = pictures().front();
    // One known to be none to have, a picture too large say: the owner's.
    keep_logo(logos_dir(), {thumbnail_url(big.id, big.thumbnail), "", ""});
    CHECK(logo(big.id, out, error));
    CHECK_EQ(out.owner, std::string("Qwen"));
    CHECK_EQ(out.bytes.size(), std::size_t{500});
    // Nothing named for a repository becomes a way out of the folder.
    keep_logo(logos_dir(), {"a/../../escaped", "image/png", picture("png", 100)});
    CHECK(!std::filesystem::exists(dir.path() / "escaped"));
    CHECK_EQ(pictures().size(), std::size_t{2});

#if !defined(_WIN32)
    // Windows finds curl beside itself whatever PATH says, so only here can
    // a machine be made that cannot reach the hub.
    const NoCurl offline;
    // Too old to believe, and the hub not there: the old one, not nothing.
    age(logos_dir() / "logo-qwen", 40);
    CHECK(logo("unsloth/Qwen3.8-27B-GGUF", out, error));
    CHECK_EQ(out.mime, std::string("image/png"));
    // A repository's own picture as well.
    age(kept_picture, 40);
    CHECK(logo(mascot.id, out, error));
    CHECK_EQ(out.owner, std::string("dealignai/Bonsai-GGUF"));
    CHECK_EQ(out.bytes.size(), std::size_t{700});
    // Never fetched, and the hub not there: no telling, so no answer.
    CHECK(!logo("bartowski/Original-GGUF", out, error));
    CHECK(!error.empty());
#endif
}

TEST(what_was_said_of_each_repositorys_logo_is_read_back_from_before) {
    // owners.json as an earlier Crucible wrote it, with no pictures of their
    // own, beside one that has one.
    TempDir              dir;
    const ScopedDataHome home(dir.path());
    std::filesystem::create_directories(logos_dir());
    {
        std::ofstream file(logos_dir() / "owners.json", std::ios::binary);
        file << R"({"unsloth/qwen3.8-27b-gguf": ["Qwen", 1700000000],)"
                R"( "dealignai/bonsai-gguf": ["Qwen", 1700000000, "https://huggingface.co/dealignai/Bonsai-GGUF/resolve/main/m.png"],)"
                R"( "bad/one": ["Qwen", "then"]})";
    }
    CHECK_EQ(remembered_owner("unsloth/Qwen3.8-27B-GGUF"), std::string("Qwen"));
    CHECK(remembered_thumbnail("unsloth/Qwen3.8-27B-GGUF").empty());
    CHECK_EQ(remembered_thumbnail("dealignai/Bonsai-GGUF"),
             std::string("https://huggingface.co/dealignai/Bonsai-GGUF/resolve/main/m.png"));
    CHECK(remembered_owner("bad/one").empty());
}

TEST(logos_come_from_the_hub_when_asked_for_real) {
    if (std::getenv("CRUCIBLE_LIVE_HUB") == nullptr) {
        return;   // the network, only when asked for
    }
    TempDir              dir;
    const ScopedDataHome home(dir.path());
    Logo                 out;
    std::string          error;
    // Asked for by its id alone: its card is asked of the hub, and the logo
    // is Qwen's, a picture, and kept.
    CHECK(logo("unsloth/Qwen3-8B-GGUF", out, error));
    CHECK_EQ(out.owner, std::string("Qwen"));
    CHECK(!out.mime.empty());
    CHECK_EQ(remembered_owner("unsloth/Qwen3-8B-GGUF"), std::string("Qwen"));
    bool fresh = false;
    CHECK(kept_logo(logos_dir(), "Qwen", out, fresh) && fresh && !out.mime.empty());
    // A user's, found as one after not being an organization.
    Listing user;
    user.id = "bartowski/anything-GGUF";
    remember_logos({user});
    CHECK(logo(user.id, out, error));
    CHECK(!out.mime.empty());
    // A user who never chose a picture has none; nor has a name nobody has.
    Listing plain;
    plain.id = "mradermacher/anything-GGUF";
    Listing nobody;
    nobody.id = "nobody-xyz-123/nothing-456";
    remember_logos({plain, nobody});
    CHECK(logo(plain.id, out, error));
    CHECK(out.mime.empty());
    CHECK(logo(nobody.id, out, error));
    CHECK(out.mime.empty());
    // A card that names a picture of its own, a file of the repository: that,
    // asked for by the repository's id alone.
    CHECK(logo("dealignai/Bonsai-2-27B-Ternary-CRACK-GGUF", out, error));
    CHECK_EQ(out.owner, std::string("dealignai/Bonsai-2-27B-Ternary-CRACK-GGUF"));
    CHECK_EQ(out.mime, std::string("image/png"));
    // And one whose picture is far larger than any logo: its owner's instead.
    CHECK(logo("llmfan46/gemma-4-Ortenzya-The-Creative-Wordsmith-31B-it-uncensored-heretic-GGUF", out, error));
    CHECK(out.owner.find('/') == std::string::npos);
    if (!error.empty()) {
        std::printf("      %s\n", error.c_str());
    }
}
