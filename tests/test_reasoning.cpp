// SPDX-License-Identifier: MIT
//
// How hard a model thinks, and whether: what each one takes, and what it is
// sent. See llm/reasoning.hpp.
//
// The templates below are cut down from the real ones they are named after,
// each to the part that decides: Qwen 3.8's refuses an effort it does not
// know and reads "high" as "xhigh", Inkling 2 Mini's maps seven words to a
// number, gpt-oss's writes whatever it is given into its system message,
// DeepSeek V4 Flash's, Solar Open's and Muse Spark's read a word or a few and
// write anything else as their default, Cohere's reads only "none", and
// DeepSeek R1's opens a thinking block at the start of every reply.
#include "test_helpers.hpp"

#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "crucible/llm/batch_chat.hpp"
#include "crucible/llm/loaded_model.hpp"
#include "crucible/llm/open_chat.hpp"
#include "crucible/llm/reasoning.hpp"
#include "crucible/llm/remote_model.hpp"
#include "scripted_model.hpp"

namespace {

using crucible::reasoning::Profile;
using crucible::reasoning::Thinking;
using json = nlohmann::json;
namespace wire = crucible::remote::detail;

/// ChatML, as most open models' templates are written.
constexpr const char* kPlain = R"({%- for message in messages -%}
{{- '<|im_start|>' + message.role + '\n' + message.content + '<|im_end|>\n' -}}
{%- endfor -%}
{%- if add_generation_prompt -%}{{- '<|im_start|>assistant\n' -}}{%- endif -%})";

/// Qwen 3.8's: a switch for thinking, and three efforts, "high" read as
/// "xhigh" and anything else refused.
constexpr const char* kQwen = R"({%- if enable_thinking is undefined or enable_thinking is true %}
    {%- set effort = reasoning_effort|default('xhigh') %}
    {%- if effort == 'high' %}{%- set effort = 'xhigh' %}{%- endif %}
    {%- if effort not in ('xhigh', 'medium', 'low') %}
        {{- raise_exception('Unexpected reasoning effort ' ~ effort) }}
    {%- endif %}
    {{- '<|im_start|>system\nReasoning effort: ' + effort + '<|im_end|>\n' }}
{%- endif %}
{%- for message in messages -%}
{{- '<|im_start|>' + message.role + '\n' + message.content + '<|im_end|>\n' -}}
{%- endfor -%}
{%- if add_generation_prompt -%}{{- '<|im_start|>assistant\n' -}}
{%- if enable_thinking is defined and enable_thinking is false %}{{- '<think>\n\n</think>\n\n' }}{%- endif %}
{%- endif -%})";

/// Inkling 2 Mini's: seven words to a number, "none" among them.
constexpr const char* kInkling = R"({%- set effort_map = {"none": 0.0, "minimal": 0.1, "low": 0.2, "medium": 0.7, "high": 0.9, "xhigh": 0.99, "max": 0.99} -%}
{%- set eff = reasoning_effort if reasoning_effort is defined and reasoning_effort is not none else 0.9 -%}
{%- if eff is string -%}
  {%- if eff not in effort_map -%}{{- raise_exception("Unknown reasoning_effort: " ~ eff) -}}{%- endif -%}
  {%- set num = effort_map[eff] -%}
{%- else -%}{%- set num = eff | float -%}{%- endif -%}
{{- '<|im_start|>system\nThinking effort level: ' ~ num ~ '<|im_end|>\n' -}}
{%- for message in messages -%}
{{- '<|im_start|>' + message.role + '\n' + message.content + '<|im_end|>\n' -}}
{%- endfor -%}
{%- if add_generation_prompt -%}{{- '<|im_start|>assistant\n' -}}{%- endif -%})";

/// A template that writes any word into its system message, as gpt-oss's
/// harmony format does.
constexpr const char* kHarmony = R"({{- '<|start|>system<|message|>Reasoning: ' + (reasoning_effort|default('medium')) + '<|end|>' -}}
{%- for message in messages -%}
{{- '<|start|>' + message.role + '<|message|>' + message.content + '<|end|>' -}}
{%- endfor -%}
{%- if add_generation_prompt -%}{{- '<|start|>assistant<|channel|>' -}}{%- endif -%})";

/// DeepSeek V4 Flash's: a line for high and one for max, and nothing for any
/// other word, which is how it is with no effort said.
constexpr const char* kDeepSeekFlash = R"({%- if not thinking is defined -%}
  {%- if enable_thinking is defined -%}{%- set thinking = enable_thinking -%}{%- else -%}{%- set thinking = false -%}{%- endif -%}
{%- endif -%}
{%- if thinking and reasoning_effort is defined and reasoning_effort == 'high' -%}{{- 'Reasoning Effort: Absolute maximum.\n\n' -}}
{%- elif thinking and reasoning_effort is defined and reasoning_effort == 'max' -%}{{- 'Reasoning Effort: Beyond maximum.\n\n' -}}
{%- endif -%}
{%- for message in messages -%}{{- '<|' + message.role + '|>' + message.content -}}{%- endfor -%}
{%- if add_generation_prompt -%}{{- '<|Assistant|>' -}}{%- if thinking -%}{{- '<think>' -}}{%- else -%}{{- '</think>' -}}{%- endif -%}{%- endif -%})";

/// Solar Open's: "high" unless told otherwise, and low or minimal answered
/// with its thinking left out.
constexpr const char* kSolar = R"({%- set reasoning_effort = reasoning_effort if reasoning_effort is defined else "high" -%}
{%- for message in messages -%}{{- '<|begin|>' + message.role + '<|content|>' + message.content + '<|end|>' -}}{%- endfor -%}
{%- if add_generation_prompt -%}
  {%- if reasoning_effort in ["low", "minimal"] -%}{{- '<|begin|>assistant<|think|><|end|>' -}}{%- endif -%}
  {{- '<|begin|>assistant' -}}
{%- endif -%})";

/// Muse Spark's: a strength for each of four words, and none said for the rest.
constexpr const char* kMuse = R"({%- set reasoning_effort = reasoning_effort | default(none) -%}
{%- set strengths = {'minimal': 1, 'low': 16, 'medium': 64, 'high': 256} -%}
{%- if reasoning_effort in strengths -%}{{- '<|im_start|>system\nReasoning strength: ' ~ strengths[reasoning_effort] ~ '.<|im_end|>\n' -}}{%- endif -%}
{%- for message in messages -%}
{{- '<|im_start|>' + message.role + '\n' + message.content + '<|im_end|>\n' -}}
{%- endfor -%}
{%- if add_generation_prompt -%}{{- '<|im_start|>assistant\n' -}}{%- endif -%})";

/// Cohere's: "none" answers at once, and every other word is its default.
constexpr const char* kNoneOnly = R"({%- if reasoning_effort is defined and reasoning_effort == 'none' -%}{{- '<|im_start|>system\nAnswer at once.<|im_end|>\n' -}}{%- endif -%}
{%- for message in messages -%}
{{- '<|im_start|>' + message.role + '\n' + message.content + '<|im_end|>\n' -}}
{%- endfor -%}
{%- if add_generation_prompt -%}{{- '<|im_start|>assistant\n' -}}{%- endif -%})";

/// DeepSeek R1's: a thinking block opened at the start of every reply, which
/// only a prompt written here can shut. An earlier answer's thinking is cut
/// from it, which is how llama.cpp knows the block's tags.
constexpr const char* kOpens = R"({%- for message in messages -%}
{%- if message.role == 'user' -%}{{- '<|User|>' + message.content -}}
{%- elif message.role == 'assistant' -%}
{%- set content = message.content -%}
{%- if '</think>' in content -%}{%- set content = content.split('</think>')[-1] -%}{%- endif -%}
{{- '<|Assistant|>' + content + '<|end|>' -}}
{%- else -%}{{- message.content -}}{%- endif -%}
{%- endfor -%}
{%- if add_generation_prompt -%}{{- '<|Assistant|><think>\n' -}}{%- endif -%})";

/// Gemma 4's way of writing a turn, which is not one llama.cpp's own list of
/// formats knows. `<say>` is this one's own, so that a script can tell a
/// prompt written with it from any other.
constexpr const char* kUnlisted = R"({%- for message in messages -%}
{{- '<|turn>' + message.role + '\n' + message.content + '<turn|>\n' -}}
{%- endfor -%}
{%- if add_generation_prompt -%}{{- '<|turn>model\n<say>' -}}{%- endif -%})";

/// Seed OSS's, which is on that list, and whose thinking stands between
/// markers of its own.
constexpr const char* kSeed = R"({%- for message in messages -%}
{{- '<seed:bos>' + message.role + '\n' -}}
{%- if message.role == 'assistant' and message.reasoning_content -%}
{{- '<seed:think>' + message.reasoning_content + '</seed:think>' -}}
{%- endif -%}
{{- message.content + '<seed:eos>' -}}
{%- endfor -%}
{%- if add_generation_prompt -%}{{- '<seed:bos>assistant\n' -}}{%- endif -%})";

/// A request's body for `model` at `endpoint`, as `request` and what is
/// known of the model shape it.
json body_for(std::string_view endpoint, std::string_view model, std::string_view effort, std::string_view thinking,
              const crucible::remote::ModelFacts& facts = {}, const crucible::remote::Quirks& quirks = {}) {
    const std::vector<crucible::ChatMessage> messages{{"user", "Hello"}};
    const crucible::ModelParams              params;
    const crucible::ChatRequest              request{messages, params, effort, thinking};
    return json::parse(wire::openai_body(model, request, facts, quirks, endpoint));
}

}  // namespace

TEST(the_nearest_level_a_model_takes_stands_in_for_one_it_does_not) {
    using crucible::reasoning::nearest;
    const std::vector<std::string> gpt_oss{"low", "medium", "high"};
    CHECK_EQ(nearest(gpt_oss, "medium"), std::string("medium"));
    CHECK_EQ(nearest(gpt_oss, "max"), std::string("high"));
    CHECK_EQ(nearest(gpt_oss, "xhigh"), std::string("high"));
    CHECK_EQ(nearest(gpt_oss, "minimal"), std::string("low"));
    // Nothing asked, a model with no levels, or a word that is not one.
    CHECK_EQ(nearest(gpt_oss, ""), std::string());
    CHECK_EQ(nearest({}, "high"), std::string());
    CHECK_EQ(nearest(gpt_oss, "none"), std::string());
    // Of two as near, the higher: Qwen 3.8 reads "high" as its "xhigh".
    CHECK_EQ(nearest({"low", "medium", "xhigh"}, "high"), std::string("xhigh"));
}

TEST(a_template_that_reads_no_effort_and_has_no_thinking_offers_neither) {
    const Profile profile = crucible::reasoning::from_template(kPlain);
    CHECK(profile.levels.empty());
    CHECK(profile.thinking == Thinking::None);
    CHECK(!crucible::reasoning::from_template("").takes_effort());
}

TEST(qwens_template_offers_its_three_efforts_and_a_switch) {
    const Profile profile = crucible::reasoning::from_template(kQwen);
    // "high" is written as "xhigh", so it is that level by another name, and
    // the rest are refused.
    CHECK_EQ(profile.levels.size(), std::size_t{3});
    if (profile.levels.size() == 3) {
        CHECK_EQ(profile.levels[0], std::string("low"));
        CHECK_EQ(profile.levels[1], std::string("medium"));
        CHECK_EQ(profile.levels[2], std::string("xhigh"));
    }
    CHECK_EQ(profile.standard, std::string("xhigh"));
    CHECK(profile.thinking == Thinking::Optional);
    CHECK(!profile.off_is_none);
}

TEST(inklings_template_offers_every_level_and_takes_none_for_no_thinking) {
    const Profile profile = crucible::reasoning::from_template(kInkling);
    // xhigh and max are the same number there, and max is the one named.
    const std::vector<std::string> expected{"minimal", "low", "medium", "high", "max"};
    CHECK(profile.levels == expected);
    CHECK_EQ(profile.standard, std::string("high"));
    CHECK(profile.thinking == Thinking::Optional);
    CHECK(profile.off_is_none);
}

TEST(a_harmony_template_offers_gpt_oss_three_and_always_thinks) {
    const Profile profile = crucible::reasoning::from_template(kHarmony);
    const std::vector<std::string> expected{"low", "medium", "high"};
    CHECK(profile.levels == expected);
    CHECK_EQ(profile.standard, std::string("medium"));
    CHECK(profile.thinking == Thinking::Always);
}

TEST(claudes_models_api_says_which_levels_and_whether_thinking_switches) {
    const json opus = json::parse(R"({"effort": {"supported": true, "low": {"supported": true},
        "medium": {"supported": true}, "high": {"supported": true}, "xhigh": {"supported": true},
        "max": {"supported": true}},
        "thinking": {"supported": true, "types": {"adaptive": {"supported": true},
        "disabled": {"supported": false}, "between_tools": {"supported": false}, "enabled": {"supported": false}}}})");
    const Profile always = crucible::reasoning::from_anthropic(opus);
    CHECK_EQ(always.levels.size(), std::size_t{5});
    CHECK(always.thinking == Thinking::Always);

    const json haiku = json::parse(R"({"effort": {"supported": true, "low": {"supported": true},
        "medium": {"supported": true}, "high": {"supported": true}, "xhigh": null, "max": {"supported": false}},
        "thinking": {"supported": true, "types": {"adaptive": {"supported": true}, "disabled": {"supported": true}}}})");
    const Profile switched = crucible::reasoning::from_anthropic(haiku);
    const std::vector<std::string> three{"low", "medium", "high"};
    CHECK(switched.levels == three);
    CHECK(switched.thinking == Thinking::Optional);
    CHECK(switched.thinks_unasked);

    // A model that thinks only on a budget it is given: the levels are how
    // large a budget, and it does not think unasked.
    const json budget = json::parse(R"({"effort": {"supported": false},
        "thinking": {"supported": true, "types": {"enabled": {"supported": true}, "disabled": {"supported": true}}}})");
    const Profile asked = crucible::reasoning::from_anthropic(budget);
    CHECK(!asked.levels.empty());
    CHECK(asked.thinking == Thinking::Optional);
    CHECK(!asked.thinks_unasked);
}

TEST(a_claude_is_known_by_its_family_and_version_however_a_gateway_spells_it) {
    using crucible::reasoning::claude_by_name;
    struct Case { const char* name; std::size_t levels; Thinking thinking; const char* standard; };
    for (const Case& one : {Case{"claude-opus-5-6", 5, Thinking::Always, "medium"},
                            Case{"anthropic/claude-opus-5.6", 5, Thinking::Always, "medium"},
                            Case{"claude-opus-5-5", 5, Thinking::Always, "medium"},
                            Case{"claude-opus-5", 5, Thinking::Optional, "high"},
                            Case{"anthropic/claude-sonnet-5.6:beta", 5, Thinking::Always, "medium"},
                            Case{"claude-sonnet-5-5", 5, Thinking::Optional, "high"},
                            Case{"claude-sonnet-5", 5, Thinking::Optional, "high"},
                            Case{"claude-haiku-5-5", 5, Thinking::Optional, "medium"},
                            Case{"claude-fable-5-2", 5, Thinking::Always, "high"},
                            Case{"claude-mythos-preview", 5, Thinking::Always, "high"},
                            Case{"claude-opus-4-8", 5, Thinking::Optional, "high"},
                            Case{"anthropic/claude-opus-4.6", 4, Thinking::Optional, "high"},
                            Case{"claude-sonnet-4-6", 4, Thinking::Optional, "high"},
                            Case{"claude-opus-4-5-20251101", 3, Thinking::Optional, "high"},
                            // One newer than this table is like the newest in it.
                            Case{"claude-opus-6", 5, Thinking::Always, "medium"},
                            Case{"~anthropic/claude-opus-latest", 5, Thinking::Always, "medium"}}) {
        const Profile profile = claude_by_name(one.name);
        CHECK_EQ(profile.levels.size(), one.levels);
        CHECK_EQ(profile.standard, std::string(one.standard));
        CHECK(profile.thinking == one.thinking);
        CHECK(profile.thinks_unasked);
    }
    // Before those, a budget to think with, which is only given when asked.
    for (const char* const name : {"claude-sonnet-4-5-20250929", "claude-haiku-4.5", "claude-opus-4-20250514",
                                   "claude-3-5-sonnet-20241022"}) {
        CHECK(!claude_by_name(name).thinks_unasked);
        CHECK(claude_by_name(name).thinking == Thinking::Optional);
    }
}

TEST(models_are_known_by_name_where_nothing_describes_them) {
    using crucible::reasoning::from_name;
    const Profile gpt = from_name("https://api.openai.com/v1", "gpt-5.5");
    CHECK(gpt.takes_effort());
    CHECK(gpt.off_is_none);
    CHECK(gpt.can_switch());
    CHECK(std::find(gpt.levels.begin(), gpt.levels.end(), "xhigh") != gpt.levels.end());
    CHECK(from_name("https://api.openai.com/v1", "gpt-4o").levels.empty());
    // gpt-oss wherever it is, through whoever serves it.
    CHECK_EQ(from_name("https://api.groq.com/openai/v1", "openai/gpt-oss-120b").levels.size(), std::size_t{3});
    // DeepSeek switches thinking with a field of its own.
    const Profile deepseek = from_name("https://api.deepseek.com/v1", "deepseek-flash");
    CHECK(deepseek.can_switch());
    CHECK(!deepseek.off_is_none);
    // A model nothing is known about is offered nothing.
    CHECK(from_name("http://192.168.1.9:8080/v1", "my-finetune").levels.empty());
    CHECK(from_name("http://192.168.1.9:8080/v1", "my-finetune").thinking == Thinking::None);
}

TEST(a_level_a_provider_refused_with_the_ones_it_takes_is_not_asked_for_again) {
    crucible::remote::Quirks quirks;
    CHECK(wire::adapt(quirks, "openai",
                      "Unsupported value: 'reasoning_effort' does not support 'xhigh' with this model. Supported "
                      "values are: 'low', 'medium', and 'high'."));
    const std::vector<std::string> three{"low", "medium", "high"};
    CHECK(quirks.efforts == three);
    CHECK(quirks.no_none);
    CHECK(!quirks.no_effort);
    // The same refusal again teaches nothing new, and the field goes.
    CHECK(wire::adapt(quirks, "openai",
                      "Unsupported value: 'reasoning_effort' does not support 'xhigh' with this model. Supported "
                      "values are: 'low', 'medium', and 'high'."));
    CHECK(quirks.no_effort);

    crucible::remote::Quirks gemini;
    CHECK(wire::adapt(gemini, "openai", "Invalid reasoning effort: valid values are high, low, medium, none"));
    CHECK(!gemini.no_none);
    CHECK_EQ(gemini.efforts.size(), std::size_t{3});
}

TEST(a_request_carries_the_level_the_model_takes_and_thinking_only_where_it_switches) {
    const std::vector<crucible::ChatMessage> messages{{"user", "Hello"}};
    crucible::ModelParams params;
    const auto body = [&](std::string_view endpoint, std::string_view model, std::string_view effort,
                          std::string_view thinking, const crucible::remote::Quirks& quirks = {}) {
        const crucible::ChatRequest request{messages, params, effort, thinking};
        return json::parse(wire::openai_body(model, request, {}, quirks, endpoint));
    };
    // OpenAI: the level nearest, and "none" for no thinking.
    CHECK_EQ(body("https://api.openai.com/v1", "gpt-5.5", "max", "")["reasoning_effort"].get<std::string>(),
             std::string("xhigh"));
    CHECK_EQ(body("https://api.openai.com/v1", "gpt-5.5", "high", "off")["reasoning_effort"].get<std::string>(),
             std::string("none"));
    // One that cannot be switched off is not told to.
    CHECK(!body("https://api.openai.com/v1", "o3", "", "off").contains("reasoning_effort"));
    // DeepSeek's switch, and the effort beside it while it thinks.
    const json deep = body("https://api.deepseek.com/v1", "deepseek-flash", "medium", "on");
    CHECK_EQ(deep["thinking"]["type"].get<std::string>(), std::string("enabled"));
    CHECK_EQ(deep["reasoning_effort"].get<std::string>(), std::string("high"));
    const json quiet = body("https://api.deepseek.com/v1", "deepseek-flash", "medium", "off");
    CHECK_EQ(quiet["thinking"]["type"].get<std::string>(), std::string("disabled"));
    CHECK(!quiet.contains("reasoning_effort"));
    // OpenRouter's one object.
    CHECK_EQ(body("https://openrouter.ai/api/v1", "openai/gpt-5.5", "low", "")["reasoning"]["effort"].get<std::string>(),
             std::string("low"));
    CHECK(!body("https://openrouter.ai/api/v1", "openai/gpt-5.5", "", "off")["reasoning"]["enabled"].get<bool>());
    // A Qwen on somebody's llama-server, switched through its template.
    CHECK(!body("http://192.168.1.9:8080/v1", "qwen3-32b", "", "off")["chat_template_kwargs"]["enable_thinking"]
               .get<bool>());
    // A level the provider refused, and the ones it said it takes.
    crucible::remote::Quirks learned;
    learned.efforts = {"low", "medium", "high"};
    CHECK_EQ(body("https://api.openai.com/v1", "gpt-6-astra", "max", "", learned)["reasoning_effort"].get<std::string>(),
             std::string("high"));
}

TEST(a_claude_is_switched_off_and_its_effort_kept_to_what_it_takes_without_thinking) {
    crucible::remote::ModelFacts facts;
    facts.effort            = true;
    facts.adaptive_thinking = true;
    facts.thinking_off      = true;
    facts.described         = true;
    facts.reasoning.levels  = {"low", "medium", "high", "xhigh", "max"};
    facts.reasoning.thinking = Thinking::Optional;
    const std::vector<crucible::ChatMessage> messages{{"user", "Hello"}};
    crucible::ModelParams params;
    const auto body = [&](std::string_view effort, std::string_view thinking) {
        const crucible::ChatRequest request{messages, params, effort, thinking};
        return json::parse(wire::anthropic_body("claude-haiku-5-5", request, facts, {}));
    };
    const json on = body("max", "");
    CHECK_EQ(on["thinking"]["type"].get<std::string>(), std::string("adaptive"));
    CHECK_EQ(on["output_config"]["effort"].get<std::string>(), std::string("max"));
    // Thinking off is refused above high, so the effort comes down to it.
    const json off = body("max", "off");
    CHECK_EQ(off["thinking"]["type"].get<std::string>(), std::string("disabled"));
    CHECK_EQ(off["output_config"]["effort"].get<std::string>(), std::string("high"));

    // A Claude that thinks on a budget is given one sized by the level, and
    // only when thinking is asked for.
    crucible::remote::ModelFacts older;
    older.thinking_budget = true;
    older.thinking_off    = true;
    older.described       = true;
    older.reasoning       = crucible::reasoning::from_anthropic(json::parse(
        R"({"thinking": {"supported": true, "types": {"enabled": {"supported": true}, "disabled": {"supported": true}}}})"));
    // A provider's seat sends no cap of its own (see expert.set), and the
    // budget is part of the reply's.
    params.max_tokens = -1;
    const crucible::ChatRequest asked{messages, params, "high", "on"};
    const json budget = json::parse(wire::anthropic_body("claude-sonnet-4-5", asked, older, {}));
    CHECK_EQ(budget["thinking"]["type"].get<std::string>(), std::string("enabled"));
    CHECK_EQ(budget["thinking"]["budget_tokens"].get<int>(), 16000);
    CHECK(!budget.contains("output_config"));
    const crucible::ChatRequest unasked{messages, params, "high", ""};
    CHECK(!json::parse(wire::anthropic_body("claude-sonnet-4-5", unasked, older, {})).contains("thinking"));
}

TEST(a_template_that_reads_a_word_or_two_gives_its_own_default_for_medium) {
    using crucible::reasoning::from_template;
    using crucible::reasoning::nearest;
    // DeepSeek V4 Flash's reads high and max. Every other word is its
    // default, which is no level above "high" but the medium below it.
    const Profile flash = from_template(kDeepSeekFlash);
    const std::vector<std::string> three{"medium", "high", "max"};
    CHECK(flash.levels == three);
    CHECK_EQ(flash.standard, std::string("medium"));
    CHECK(flash.thinking == Thinking::Optional);
    CHECK_EQ(nearest(flash.levels, "low"), std::string("medium"));
    // Solar Open's reads low, and leaves its thinking out for it: the box's
    // medium is its own default rather than that.
    const Profile solar = from_template(kSolar);
    const std::vector<std::string> two{"low", "medium"};
    CHECK(solar.levels == two);
    CHECK_EQ(solar.standard, std::string("medium"));
    CHECK_EQ(nearest(solar.levels, "medium"), std::string("medium"));
    CHECK_EQ(nearest(solar.levels, "max"), std::string("medium"));
    CHECK_EQ(nearest(solar.levels, "minimal"), std::string("low"));
    // Muse Spark's reads four words, medium among them. The words it does not
    // know are no level of its, and its default is none of the four.
    const Profile muse = from_template(kMuse);
    const std::vector<std::string> four{"minimal", "low", "medium", "high"};
    CHECK(muse.levels == four);
    CHECK(muse.standard.empty());
    CHECK_EQ(nearest(muse.levels, "max"), std::string("high"));
    // Cohere's reads "none" alone: no effort to offer, and a way not to think.
    const Profile cohere = from_template(kNoneOnly);
    CHECK(cohere.levels.empty());
    CHECK(cohere.thinking == Thinking::Optional);
    CHECK(cohere.off_is_none);
}

TEST(a_server_that_hears_only_an_effort_is_switched_by_one) {
    // Ollama and LiteRT-LM: nothing said to the template reaches it.
    crucible::remote::ModelFacts facts;
    facts.reasoning = crucible::reasoning::from_template(kQwen, false);
    crucible::remote::Quirks quirks;
    quirks.effort_switches = true;
    const auto asked = [&](std::string_view effort, std::string_view thinking) {
        const json body = body_for("http://127.0.0.1:8090/v1", "m", effort, thinking, facts, quirks);
        CHECK(!body.contains("chat_template_kwargs"));
        return body.value("reasoning_effort", std::string());
    };
    CHECK_EQ(asked("", "off"), std::string("none"));
    CHECK_EQ(asked("high", "off"), std::string("none"));
    CHECK_EQ(asked("", "on"), std::string("medium"));   // on is an effort too
    CHECK_EQ(asked("", ""), std::string());             // and with several, the one it has is its own
    // With nothing but the switch, nothing said is on: a template may have it
    // off until it is told, and the menu says it thinks.
    facts.reasoning.levels.clear();
    CHECK_EQ(asked("", ""), std::string("medium"));
    CHECK_EQ(asked("", "off"), std::string("none"));
}

TEST(a_model_whose_template_a_server_renders_thinks_unless_it_is_told_not_to) {
    crucible::remote::ModelFacts facts;
    facts.reasoning = crucible::reasoning::from_template(kQwen, false);
    const auto said = [&](std::string_view thinking) {
        const json body = body_for("http://127.0.0.1:8090/v1", "m", "", thinking, facts);
        return body.contains("chat_template_kwargs") ? body["chat_template_kwargs"].value("enable_thinking", json()) : json();
    };
    CHECK(said("") == json(true));
    CHECK(said("on") == json(true));
    CHECK(said("off") == json(false));
    // One that has no such switch is told nothing, and neither is a server
    // of the user's own, whose template nobody here has read.
    facts.reasoning = crucible::reasoning::from_template(kPlain, false);
    CHECK(said("") == json());
    facts = {};
    CHECK(said("") == json());
}

TEST(a_template_mlx_renders_is_told_only_what_its_variables_can_say) {
    using crucible::reasoning::from_template;
    // A block the template opens is shut by a prompt written here, and by
    // nothing a server rendering the template can be told.
    CHECK(from_template(kOpens).thinking == Thinking::Optional);
    CHECK(from_template(kOpens, false).thinking == Thinking::Always);
    CHECK(from_template(kQwen, false).thinking == Thinking::Optional);

    // An MLX folder's template, from either file it is kept in.
    TempDir dir;
    const std::filesystem::path qwen = dir.path() / "Qwen-MLX";
    std::filesystem::create_directories(qwen);
    std::ofstream(qwen / "chat_template.jinja", std::ios::binary) << kQwen;
    const Profile served = crucible::reasoning::of_local_model(qwen);
    CHECK(served.can_switch());
    CHECK_EQ(served.levels.size(), std::size_t{3});
    CHECK_EQ(served.source, std::string("template"));
    const std::filesystem::path r1 = dir.path() / "R1-MLX";
    std::filesystem::create_directories(r1);
    std::ofstream(r1 / "tokenizer_config.json", std::ios::binary)
        << json{{"chat_template", json::array({json{{"name", "default"}, {"template", kOpens}}})}}.dump();
    CHECK(crucible::reasoning::of_local_model(r1).thinking == Thinking::Always);

    // Told in the template's own variables, which MLX's server reads from
    // chat_template_kwargs and nowhere else.
    crucible::remote::ModelFacts facts;
    facts.reasoning = served;
    const json asked = body_for("http://127.0.0.1:8090/v1", "default_model", "high", "", facts);
    CHECK_EQ(asked["chat_template_kwargs"].value("reasoning_effort", ""), std::string("xhigh"));
    const json quiet = body_for("http://127.0.0.1:8090/v1", "default_model", "high", "off", facts);
    CHECK(!quiet["chat_template_kwargs"].value("enable_thinking", true));
    CHECK(!quiet["chat_template_kwargs"].contains("reasoning_effort"));
    CHECK(!quiet.contains("reasoning_effort"));
    crucible::remote::ModelFacts inkling;
    inkling.reasoning = from_template(kInkling);
    CHECK_EQ(body_for("http://127.0.0.1:8090/v1", "default_model", "", "off", inkling)["chat_template_kwargs"].value(
                 "reasoning_effort", ""),
             std::string("none"));
}

TEST(a_model_that_thinks_only_when_asked_is_told_no_effort_until_it_is) {
    // gpt-5.1 does not reason unless it is told how hard to.
    CHECK(!body_for("https://api.openai.com/v1", "gpt-5.1", "medium", "").contains("reasoning_effort"));
    CHECK_EQ(body_for("https://api.openai.com/v1", "gpt-5.1", "high", "on")["reasoning_effort"].get<std::string>(),
             std::string("high"));
    CHECK_EQ(body_for("https://api.openai.com/v1", "gpt-5.1", "high", "off")["reasoning_effort"].get<std::string>(),
             std::string("none"));
    // Nor does a Claude that thinks on a budget, asked through OpenRouter.
    const char* const sonnet = "anthropic/claude-sonnet-4.5";
    CHECK(!body_for("https://openrouter.ai/api/v1", sonnet, "medium", "").contains("reasoning"));
    CHECK_EQ(body_for("https://openrouter.ai/api/v1", sonnet, "medium", "on")["reasoning"].value("effort", ""),
             std::string("medium"));
    CHECK(!body_for("https://openrouter.ai/api/v1", sonnet, "medium", "off")["reasoning"].value("enabled", true));
    // One that thinks unasked is told its effort with nothing said either way.
    CHECK_EQ(body_for("https://openrouter.ai/api/v1", "anthropic/claude-opus-4.8", "low", "")["reasoning"].value(
                 "effort", ""),
             std::string("low"));
}

TEST(thinking_is_switchable_only_where_the_request_can_say_so) {
    // A Qwen 3 or a DeepSeek V4 at a door that hears no switch but "none"
    // thinks whatever the box says, and is not told otherwise.
    CHECK(wire::profile_of("openai", "https://api.together.xyz/v1", "Qwen/Qwen3-235B-A22B", {}, {}).thinking
          == Thinking::Always);
    CHECK(wire::profile_of("openai", "https://api.fireworks.ai/inference/v1",
                           "accounts/fireworks/models/deepseek-v4-flash", {}, {})
              .thinking
          == Thinking::Always);
    const json together = body_for("https://api.together.xyz/v1", "Qwen/Qwen3-235B-A22B", "", "off");
    CHECK(!together.contains("reasoning_effort"));
    CHECK(!together.contains("chat_template_kwargs"));
    // Where the request has a word for it, it switches: OpenRouter's,
    // DeepSeek's own, a server on this network's, and "none" at OpenAI.
    CHECK(wire::profile_of("openai", "https://openrouter.ai/api/v1", "qwen/qwen3-32b", {}, {}).can_switch());
    CHECK(wire::profile_of("openai", "https://api.deepseek.com/v1", "deepseek-v4-flash", {}, {}).can_switch());
    CHECK(wire::profile_of("openai", "http://192.168.1.9:8080/v1", "qwen3-32b", {}, {}).can_switch());
    CHECK(wire::profile_of("openai", "https://api.openai.com/v1", "gpt-5.5", {}, {}).can_switch());
    // And the box is told the same.
    crucible::Provider fireworks;
    fireworks.kind     = "openai";
    fireworks.base_url = "https://api.fireworks.ai/inference/v1";
    bool settled = false;
    CHECK(crucible::remote::provider_profile(fireworks, "deepseek-v4-flash", settled).thinking == Thinking::Always);
    CHECK(settled);
}

TEST(a_model_here_is_told_how_hard_to_think_in_its_own_templates_words) {
    using crucible::detail::told_prompt;
    const std::vector<crucible::ChatMessage> messages{{"system", "Be brief."}, {"user", "Hello"}};
    const auto with = [](const std::string& prompt, const std::string& words) {
        return prompt.find("Be brief.") != std::string::npos && prompt.find(words) != std::string::npos;
    };
    // The level each takes nearest the one asked. None of these reads a
    // "Reasoning: high" in the system message, which is all they used to get.
    CHECK(with(told_prompt(kQwen, messages, "low", ""), "Reasoning effort: low"));
    CHECK(with(told_prompt(kQwen, messages, "max", ""), "Reasoning effort: xhigh"));
    CHECK(with(told_prompt(kInkling, messages, "low", "on"), "Thinking effort level: 0.2"));
    CHECK(with(told_prompt(kMuse, messages, "medium", ""), "Reasoning strength: 64"));
    CHECK(with(told_prompt(kHarmony, messages, "xhigh", ""), "Reasoning: high"));
    CHECK(with(told_prompt(kDeepSeekFlash, messages, "max", ""), "Beyond maximum"));
    // And how the reply it asks for starts: inside a thinking block for
    // DeepSeek R1's, which the model therefore never opens itself.
    std::string opened;
    CHECK(with(told_prompt(kOpens, messages, "", "", &opened), "<think>"));
    CHECK_EQ(opened, std::string("<think>"));
    CHECK(with(told_prompt(kQwen, messages, "low", "", &opened), "low"));
    CHECK_EQ(opened, std::string());
}

TEST(a_model_here_told_not_to_think_is_asked_through_its_own_template) {
    const std::vector<crucible::ChatMessage> messages{{"system", "Be brief."}, {"user", "Hello"}};
    const auto told_prompt = [&messages](const std::string& source) {
        // "off" over whatever effort the box is set to.
        return crucible::detail::told_prompt(source, messages, "high", "off");
    };
    // Qwen's writes an empty thinking block, and its effort is left out.
    const std::string qwen = told_prompt(kQwen);
    CHECK(qwen.find("Be brief.") != std::string::npos);
    CHECK(qwen.find("<think>\n\n</think>\n\n") != std::string::npos);
    CHECK(qwen.find("Reasoning effort") == std::string::npos);
    // Inkling's is told "none", which is its way of not thinking.
    const std::string inkling = told_prompt(kInkling);
    CHECK(inkling.find("Thinking effort level: 0") != std::string::npos);
    CHECK(inkling.find("Thinking effort level: 0.9") == std::string::npos);
    // One that opens a block whatever it is told has it shut after it.
    const std::string r1 = told_prompt(kOpens);
    CHECK(r1.size() > 8 && r1.compare(r1.size() - 8, 8, "</think>") == 0);
    // A template that will not write the conversation so leaves the chat's
    // own way of asking.
    const std::string refusing = std::string("{%- if enable_thinking is defined and enable_thinking is false -%}"
                                             "{{- raise_exception('Thinking is always on here') -}}{%- endif -%}")
                               + kPlain;
    CHECK(told_prompt(refusing).empty());
}

TEST(a_model_is_asked_through_its_own_template_where_the_list_of_formats_will_not_do) {
    using crucible::detail::goes_by_its_template;
    // On llama.cpp's list, with no thinking or with the markers every filter
    // knows: asked as they always have been.
    CHECK(!goes_by_its_template(kPlain));
    CHECK(!goes_by_its_template(kQwen));
    CHECK(!goes_by_its_template(kHarmony));
    // Not on it: Gemma 4 was asked "user: Hello", and so were Muse, Inkling
    // and MiniMax.
    CHECK(goes_by_its_template(kUnlisted));
    CHECK(goes_by_its_template(kOpens));
    // On it, with thinking that was shown as part of the answer.
    CHECK(goes_by_its_template(kSeed));
    // One nothing here can read is left to the last resort.
    CHECK(!goes_by_its_template("{% for message in messages %}{{ message.content }}"));
    CHECK(!goes_by_its_template(""));
}

MODEL_TEST(a_model_whose_format_is_not_on_the_list_is_asked_in_it) {
    ScriptedModel script;
    script.says          = {"Lost", "</s>", "<say>", "Found"};
    script.marks         = {"<say>"};
    script.chat_template = kUnlisted;
    const Scripted scripted(script, 2);
    if (scripted.model == nullptr) {
        return;
    }
    CHECK(scripted.model->by_its_template());
    const std::vector<crucible::ChatMessage> messages{{"system", "Be brief."}, {"user", "Hello"}};
    // As it is measured, and as a delegator is scored on it.
    CHECK_EQ(scripted.model->format_chat(messages, true),
             std::string("<|turn>system\nBe brief.<turn|>\n<|turn>user\nHello<turn|>\n<|turn>model\n<say>"));
    std::string        said;
    crucible::ChatSink sink;
    sink.on_text = [&said](std::string_view text) { said += text; };
    CHECK_EQ(scripted.model->chat(crucible::ChatRequest{messages, scripted.params, {}}, sink).error, std::string());
    CHECK_EQ(said, std::string("Found"));

    // And in a batch, whose replies its own reader sorts once they are over.
    said.clear();
    BatchChat                batch(*scripted.model, 2);
    const crucible::ChatResult result = batch.chat(messages, scripted.params, sink);
    CHECK_EQ(result.error, std::string());
    CHECK_EQ(said, std::string("Found"));
}

MODEL_TEST(thinking_between_a_models_own_markers_is_told_from_its_answer) {
    // Special tokens, as Seed's and Cohere's are, which a reply is written
    // without: the thought ran straight on into the answer.
    ScriptedModel script;
    script.says          = {"<seed:think>", "Hm", "</seed:think>", "Paris"};
    script.special       = {"<seed:think>", "</seed:think>"};
    script.chat_template = kSeed;
    const Scripted scripted(script, 2);
    if (scripted.model == nullptr) {
        return;
    }
    const std::vector<crucible::ChatMessage> messages{{"user", "The capital of France?"}};
    std::string        said;
    std::string        thought;
    crucible::ChatSink sink;
    sink.on_text      = [&said](std::string_view text) { said += text; };
    sink.on_reasoning = [&thought](std::string_view text) { thought += text; };
    CHECK_EQ(scripted.model->chat(crucible::ChatRequest{messages, scripted.params, {}}, sink).error, std::string());
    CHECK_EQ(said, std::string("Paris"));
    CHECK_EQ(thought, std::string("Hm"));

    said.clear();
    thought.clear();
    {
        BatchChat batch(*scripted.model, 2);
        CHECK_EQ(batch.chat(messages, scripted.params, sink).error, std::string());
    }
    CHECK_EQ(said, std::string("Paris"));
    CHECK_EQ(thought, std::string("<seed:think>Hm</seed:think>Paris"));

    // Cut off while it thinks, it has not answered.
    said.clear();
    crucible::ModelParams two = scripted.params;
    two.max_tokens            = 2;
    {
        BatchChat batch(*scripted.model, 2);
        CHECK(batch.chat(messages, two, sink).stats.hit_limit);
    }
    CHECK_EQ(said, std::string());
}

MODEL_TEST(an_effort_reaches_a_model_here_through_its_own_template) {
    const Scripted scripted(says_its_level(), 2);
    if (scripted.model == nullptr) {
        return;
    }
    crucible::ChatResult result;
    const auto asked = [&](std::string_view effort, const std::string& prompt = "Hello") {
        std::string                              said;
        const std::vector<crucible::ChatMessage> messages{{"user", prompt}};
        crucible::ChatSink                       sink;
        sink.on_text = [&said](std::string_view text) { said += text; };
        result = scripted.model->chat(crucible::ChatRequest{messages, scripted.params, effort}, sink);
        CHECK_EQ(result.error, std::string());
        return said;
    };
    CHECK_EQ(asked("low"), std::string("Low"));
    CHECK_EQ(asked("high"), std::string("High"));
    CHECK_EQ(asked("max"), std::string("High"));   // the nearest it takes, where "max" is refused
    CHECK_EQ(asked(""), std::string("Unasked"));

    // The Bench asks many at once, each at the level its run is of.
    {
        BatchChat                batch(*scripted.model, 2);
        std::vector<std::string> said(3);
        std::vector<BatchChat::Ask> asks;
        std::mutex              mutex;
        std::condition_variable ended;
        std::size_t             done = 0;
        for (const char* effort : {"low", "max", ""}) {
            BatchChat::Ask one;
            one.messages     = {{"user", "Hello"}};
            one.params       = scripted.params;
            one.effort       = effort;
            one.sink.on_text = [into = &said[asks.size()]](std::string_view text) { *into += text; };
            one.done         = [&](crucible::ChatResult) {
                const std::lock_guard<std::mutex> lock(mutex);
                ++done;
                ended.notify_all();
            };
            asks.push_back(std::move(one));
        }
        batch.submit(std::move(asks));
        std::unique_lock<std::mutex> lock(mutex);
        CHECK(ended.wait_for(lock, std::chrono::seconds(60), [&] { return done == said.size(); }));
        CHECK_EQ(said[0], std::string("Low"));
        CHECK_EQ(said[1], std::string("High"));
        CHECK_EQ(said[2], std::string("Unasked"));
    }

    // A conversation its template will not write is put to it the chat's own
    // way, and the effort goes where gpt-oss would look for it.
    CHECK_EQ(asked("high", "Here is a riddle"), std::string("Unasked"));
    const std::vector<crucible::ChatMessage> riddle{{"user", "Here is a riddle"}};
    CHECK_EQ(result.stats.prompt_tokens,
             scripted.model->count_tokens(scripted.model->format_chat(crucible::detail::with_effort(riddle, "high"), true)));
    CHECK(result.stats.prompt_tokens > scripted.model->prompt_tokens(riddle));
}

MODEL_TEST(a_reply_that_begins_inside_a_thinking_block_is_still_told_from_its_thinking) {
    // DeepSeek V4's way: the prompt opens the block, so the reply begins in
    // the middle of a thought and the first marker in it is the one that
    // closes it.
    std::string source = kOpens;
    const std::string ends = "{{- '<|Assistant|><think>\\n' -}}";
    CHECK(source.find(ends) != std::string::npos);
    source.replace(source.find(ends), ends.size(),
                   "{%- if reasoning_effort is defined and reasoning_effort == 'high' -%}{{- 'Think at length.' -}}{%- endif -%}"
                   "{{- '<|Assistant|><think>' -}}");
    // In DeepSeek's own markers, which llama.cpp's list of formats has.
    for (const auto& [plain, own] : {std::pair<std::string, std::string>{"<|User|>", "<｜User｜>"},
                                     {"<|Assistant|>", "<｜Assistant｜>"},
                                     {"<|end|>", "<｜end▁of▁sentence｜>"}}) {
        for (std::size_t at = source.find(plain); at != std::string::npos; at = source.find(plain, at + own.size())) {
            source.replace(at, plain.size(), own);
        }
    }
    CHECK(!crucible::detail::goes_by_its_template(source));
    ScriptedModel script;
    script.says          = {"Unasked", "</s>", "<think>", "Hm", "</think>", "Paris"};
    script.marks         = {"<think>", "</think>"};
    script.chat_template = source;
    const Scripted scripted(script, 2);
    if (scripted.model == nullptr) {
        return;
    }
    const std::vector<crucible::ChatMessage> messages{{"user", "The capital of France?"}};
    const auto asked = [&](std::string_view effort, std::string_view thinking) {
        std::string        said;
        std::string        thought;
        crucible::ChatSink sink;
        sink.on_text      = [&said](std::string_view text) { said += text; };
        sink.on_reasoning = [&thought](std::string_view text) { thought += text; };
        CHECK(scripted.model->chat(crucible::ChatRequest{messages, scripted.params, effort, thinking}, sink).error.empty());
        return thought + "|" + said;
    };
    CHECK_EQ(asked("high", ""), std::string("Hm|Paris"));
    CHECK_EQ(asked("high", "off"), std::string("|Paris"));

    // From a batch the whole of it is one text, sorted by whoever asked.
    std::string        said;
    BatchChat::Ask     one;
    std::promise<void> ended;
    one.messages     = messages;
    one.params       = scripted.params;
    one.effort       = "high";
    one.sink.on_text = [&said](std::string_view text) { said += text; };
    one.done         = [&ended](crucible::ChatResult) { ended.set_value(); };
    BatchChat batch(*scripted.model, 1);
    batch.submit(std::move(one));
    CHECK(ended.get_future().wait_for(std::chrono::seconds(60)) == std::future_status::ready);
    CHECK_EQ(said, std::string("<think>Hm</think>Paris"));
}
