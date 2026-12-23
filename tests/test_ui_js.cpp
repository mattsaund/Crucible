// SPDX-License-Identifier: MIT
//
// The interface's text-to-markup functions.
//
// Markdown, syntax coloring and line diffs moved out of C++ and into
// ui/render.js when the window became a webview. They are the same functions
// doing the same job -- util/markdown.cpp, util/syntax.cpp and
// util/code_lines.cpp are gone -- so they are tested the same way, and the
// tests below are the old ones carried across.
//
// They run in JavaScriptCore, which is the engine WebKitGTK gives the webview
// on this platform, so this is the interpreter that will actually run them.
// The bytes are the embedded ones, not a copy: if the embed is stale, these
// fail.
#include <cctype>
#include <JavaScriptCore/JavaScript.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <vector>

#include "crucible/tools/page_calls.hpp"
#include "crucible/tools/page_storage.hpp"
#include "test_helpers.hpp"

namespace crucible::gui::web {
extern const unsigned char kRenderJs[];
extern const unsigned int  kRenderJs_size;
extern const unsigned char kPageHtml[];
extern const unsigned int  kPageHtml_size;
#if defined(CRUCIBLE_HAS_KATEX_JS)
extern const unsigned char kKatexJs[];
extern const unsigned int  kKatexJs_size;
#endif
}  // namespace crucible::gui::web

namespace {

/// A JSStringRef that releases itself, because every call below makes one.
class Str {
public:
    explicit Str(const std::string& text) : ref_(JSStringCreateWithUTF8CString(text.c_str())) {}
    explicit Str(JSStringRef ref) : ref_(ref) {}
    ~Str() { if (ref_) JSStringRelease(ref_); }
    Str(const Str&)            = delete;
    Str& operator=(const Str&) = delete;
    operator JSStringRef() const { return ref_; }   // NOLINT(google-explicit-constructor)

    std::string utf8() const {
        const std::size_t  bytes = JSStringGetMaximumUTF8CStringSize(ref_);
        std::vector<char>  buffer(bytes);
        JSStringGetUTF8CString(ref_, buffer.data(), bytes);
        return std::string(buffer.data());
    }

private:
    JSStringRef ref_;
};

/// render.js, as compiled in.
std::string render_source() {
    return std::string(reinterpret_cast<const char*>(crucible::gui::web::kRenderJs),
                       crucible::gui::web::kRenderJs_size);
}

/// One context with scripts already evaluated in it: render.js, and KaTeX
/// ahead of it for the math tests.
///
/// Built once: the tables in that file are the same every time and parsing
/// them per assertion would be the slowest part of this suite.
class Engine {
public:
    explicit Engine(const std::vector<std::string>& sources = {render_source()})
        : ctx_(JSGlobalContextCreate(nullptr)) {
        for (const std::string& source : sources) {
            const Str  script(source);
            JSValueRef thrown = nullptr;
            JSEvaluateScript(ctx_, script, nullptr, nullptr, 0, &thrown);
            if (thrown != nullptr && loaded_error_.empty()) {
                loaded_error_ = to_text(thrown);
            }
        }
    }
    ~Engine() { JSGlobalContextRelease(ctx_); }
    Engine(const Engine&)            = delete;
    Engine& operator=(const Engine&) = delete;

    const std::string& load_error() const { return loaded_error_; }

    /// Evaluate an expression and return it as a string. A thrown exception
    /// comes back as "threw: ..." so a broken call shows up as a failed
    /// comparison rather than as a crash.
    std::string eval(const std::string& expression) {
        const Str  script(expression);
        JSValueRef thrown = nullptr;
        JSValueRef value  = JSEvaluateScript(ctx_, script, nullptr, nullptr, 0, &thrown);
        if (thrown != nullptr) {
            return "threw: " + to_text(thrown);
        }
        return to_text(value);
    }

private:
    std::string to_text(JSValueRef value) const {
        JSValueRef thrown = nullptr;
        JSStringRef text  = JSValueToStringCopy(ctx_, value, &thrown);
        if (text == nullptr) {
            return "<unconvertible>";
        }
        const Str held(text);
        return held.utf8();
    }

    JSGlobalContextRef ctx_;
    std::string        loaded_error_;
};

Engine& js() {
    static Engine engine;
    return engine;
}

#if defined(CRUCIBLE_HAS_KATEX_JS)
/// render.js with KaTeX loaded first, the order the page loads them in.
Engine& js_math() {
    static Engine engine({std::string(reinterpret_cast<const char*>(crucible::gui::web::kKatexJs),
                                      crucible::gui::web::kKatexJs_size),
                          render_source()});
    return engine;
}
#endif

/// Every script in the page, in the order it loads them.
///
/// The page is one document by the time it is compiled in -- see
/// cmake/BundlePage.cmake -- so this is the error handler, then render.js,
/// then base.js and each view, then the one line that starts it all.
std::vector<std::string> page_scripts() {
    const std::string page(reinterpret_cast<const char*>(crucible::gui::web::kPageHtml),
                           crucible::gui::web::kPageHtml_size);
    std::vector<std::string> scripts;
    const std::string open = "<script>";
    for (std::size_t at = page.find(open); at != std::string::npos; at = page.find(open, at)) {
        const std::size_t start = at + open.size();
        const std::size_t close = page.find("</script>", start);
        if (close == std::string::npos) {
            break;
        }
        scripts.push_back(page.substr(start, close - start));
        at = close;
    }
    return scripts;
}

/// What stands in for a browser: enough of `window` and `document` for the
/// page's scripts to load, and nothing that draws.
///
/// The views are functions from the state to a string, on purpose, and that
/// is what makes this possible -- they can be called here, with a state made
/// up for the occasion, and what comes back can be read.
const char* const kNoBrowser = R"JS(
var window = this;
window.addEventListener = function () {};
var document = {
  compatMode: 'CSS1Compat',
  addEventListener: function () {},
  getElementById: function () { return null; },
  querySelector: function () { return null; },
  activeElement: null,
  body: { getAttribute: function () { return ''; },
          classList: { add: function () {}, remove: function () {} } },
};
var localStorage = { getItem: function () { return null; }, setItem: function () {} };
var navigator = {};
function requestAnimationFrame() {}
function setTimeout() { return 0; }
function clearTimeout() {}
)JS";

/// A state with something of everything in it: a project, seats in every
/// phase, a turn of every kind, an edit waiting.
const char* const kBusyState = R"JS(
state.config = {
  models_dir: '/models', system_prompt: 'Be exact.', reasoning_effort: 'medium',
  router: { model: 'router.gguf' },
  defaults: { temperature: 0.7, top_p: 0.9, top_k: 40, min_p: 0.05, repeat_penalty: 1.1,
              repeat_last_n: 64, max_tokens: 2048, n_ctx: 8192, n_batch: 512, n_threads: 0,
              n_gpu_layers: -1, split_mode: 'layer', flash_attn: true },
  experts: [{ id: 'physics', model: 'physics.gguf' },
            { id: 'claude', model: 'claude-opus-5-5', provider: 'anthropic' }],
  providers: [{ id: 'anthropic', kind: 'anthropic', has_key: true }],
  gpu: { mode: 'priority', priority: [1, 0], main_gpu: 0, gpu_only: true, vram_only: false },
  routing: { min_confidence: 0.6, default_expert: 'claude', keep_delegator_loaded: false },
  tools: { web_search: true, search_provider: 'brave', search_endpoint: '', search_api_key: 'k',
           search_results: 5, search_timeout: 10, search_rounds: 3, auto_edits: false,
           overflow: 'rolling', workshop_timeout: 120 },
  ui: { check_updates: true },
};
state.snapshot = {
  mood: 'loading', status: 'swapping in Physics', busy: true, delegator_ready: false,
  delegator_progress: 0.42, context_used: 7000, context_size: 8192, tokens_per_second: 31.5,
  session_usage: { input_tokens: 15300, output_tokens: 920 },
  project_usage: { input_tokens: 2500000, output_tokens: 81000 },
  notices: ['opened demo', '<b>not markup</b>'],
  linked: 'physics', resident: 'physics', version: '0.0.0', auto_edits: false,
  update: { latest: '9.9.9', page: 'https://example.test', command: 'crucible --update' },
  project: { open: true, root: '/home/me/work/demo', display: '~/work/demo', name: 'demo' },
  delegator: { model: 'router.gguf', stays_loaded: false },
  experts: [
    { id: 'math', name: 'Mathematics', tag: 'MATH', blurb: 'algebra', phase: 'dormant', progress: 0, model: 'math.gguf' },
    { id: 'physics', name: 'Physics', tag: 'PHYS', blurb: 'forces & "fields"', phase: 'loading', progress: 0.5, model: 'physics.gguf' },
    { id: 'claude', name: 'Claude', tag: 'CLD', blurb: 'everything else', phase: 'dormant', progress: 0,
      model: 'claude-opus-5-5', provider: 'Anthropic', default: true },
    { id: 'gone', name: 'Gone', tag: 'GONE', blurb: 'its file moved', phase: 'missing', progress: 0, model: 'gone.gguf' },
    { id: 'empty', name: 'Empty', tag: 'EMPT', blurb: 'no model', phase: 'unconfigured', progress: 0, model: '' },
  ],
  turns: [
    { prompt: 'why is the sky <blue>?', reply: 'Rayleigh **scattering**.\n\n```python\nprint(1)\n```',
      reasoning: 'short wavelengths scatter more', streaming: false, canceled: false, failed: false,
      tokens_per_second: 40.1, prompt_tokens: 1200, output_tokens: 56, load_ms: 2300,
      route: { expert: 'physics', confidence: 0.93, source: 'router model', detail: '' },
      actions: [{ summary: 'wrote sky.py  +1 -0', body: '+print(1)', language: 'sky.py' },
                { summary: 'searched "rayleigh" -- 3 results from wikipedia' }] },
    { prompt: 'and at sunset?', reply: 'Claude declined this request', streaming: false, canceled: false,
      failed: true, tokens_per_second: 0, prompt_tokens: 0, output_tokens: 0, load_ms: 0,
      route: { expert: 'claude', confidence: 0.4, source: 'fallback', detail: 'undecided' } },
    { prompt: 'stopped one', reply: 'half an', streaming: false, canceled: true, failed: false,
      tokens_per_second: 12, prompt_tokens: 10, output_tokens: 3, load_ms: 0 },
    { prompt: 'still going', reply: '', streaming: true, canceled: false, failed: false,
      tokens_per_second: 0, prompt_tokens: 0, output_tokens: 0, load_ms: 0 },
  ],
  pending_edit: { path: 'src/calc.py', before: 'a = 1\n', after: 'a = 2\n' },
};
state.models = { directory: '/models', models: [
  { name: 'physics.gguf', path: '/models/physics.gguf', bytes: 1200000000 },
  { name: 'kitchen-physicist-Q4_K_M.gguf', path: '/models/kitchen-physicist-Q4_K_M.gguf', bytes: 900000000 }],
  display: '/models' };
state.providers = {
  providers: [{ id: 'anthropic', name: 'Anthropic', kind: 'anthropic', base_url: '', endpoint: 'https://api.anthropic.com',
                on_your_network: false, key: { source: 'convention', present: true, variable: 'ANTHROPIC_API_KEY' },
                models: ['claude-opus-5-5'], seats: ['Claude'] },
              { id: 'box', name: 'The box', kind: 'openai', base_url: 'http://192.168.1.9:8080/v1',
                endpoint: 'http://192.168.1.9:8080/v1', on_your_network: true,
                key: { source: 'none', present: false, variable: '' }, models: [], seats: [] }],
  known: [{ name: 'Anthropic', kind: 'anthropic', base_url: '', key_variable: 'ANTHROPIC_API_KEY', note: 'Claude.' },
          { name: 'DeepSeek', kind: 'openai', base_url: 'https://api.deepseek.com/v1', key_variable: 'DEEPSEEK_API_KEY', note: '' }] };
state.devices = { gpus: [{ index: 0, name: 'RTX 4070', backend: 'CUDA', memory_total: 12e9, memory_free: 11e9 },
                         { index: 1, name: 'RTX 3060', backend: 'CUDA', memory_total: 12e9, memory_free: 6e9 }],
                  support: { split: '', gpu_only: '', vram_only: 'This backend cannot tell dedicated memory from shared.' } };
state.runtimes = { loadable: true, directory: '/data/runtimes', bytes: 5e8, runtimes: [
  { id: 'cuda', name: 'CUDA', blurb: 'NVIDIA cards', installed: true, active: true, devices: 2, bytes: 5e8,
    stale: true, source: 'downloaded', llama_tag: 'b1', built_at: '2026-10-01', needs_tag: 'b2', needs_tool: 'nvcc',
    buildable: true, blocker: '', modules: [{ name: 'libggml-cuda.so', preferred: true }] },
  { id: 'vulkan', name: 'Vulkan', blurb: 'any GPU', installed: false, active: false, devices: 0, bytes: 0,
    stale: false, source: '', llama_tag: '', built_at: '', needs_tag: 'b2', needs_tool: 'glslc',
    buildable: false, blocker: 'glslc is not installed', modules: [] }] };
state.build = { phase: 'compiling', running: true, finished: false, percent: 0.4, step: 'ggml-cuda.cu',
                label: 'compiling 40%', error: '', log: ['[40%] Building'], log_file: '/data/build.log', backend: 'cuda' };
state.trainer = { ready: false, present: true, flavor: 'cuda', python: '3.14', torch: '2.14', installed_at: '2026-10-01',
                  bytes: 6e9, note: 'bitsandbytes will not import', directory: '/data/trainer',
                  usable_gpus: ['RTX 4070'], unusable_gpus: ['RTX 5060 Ti'] };
state.flavors = [{ id: 'cuda', note: 'NVIDIA', download: 3e9, installed: 7e9, suggested: true, steps: ['PyTorch (CUDA)'] },
                 { id: 'cpu', note: 'anything', download: 3e8, installed: 1e9, suggested: false, steps: ['PyTorch'] }];
state.install = { phase: 'failed', running: false, finished: true, percent: 0, step: '', label: 'failed',
                  error: 'pip exited 1', log: ['ERROR: no matching distribution'], log_file: '/data/install.log', flavor: 'cuda' };
state.about = { version: '0.0.0', update: { latest: '9.9.9', available: true, page: 'https://example.test',
                                            command: 'crucible --update', checked_at: 1, checks: true },
                files: { config: '/c/config.json', data: '/d', models: '/models', runtimes: '/d/runtimes',
                         projects: '/d/projects', log: '/d/crucible.log' },
                trusted: ['/home/me/work/demo'] };
state.history = { sessions: [{ id: 's1', title: 'why is the sky blue', when: 'today', turns: 2 }] };
var aRecipe = function (stage, more) {
  return Object.assign({ id: 'kitchen-' + stage, name: 'Kitchen ' + stage, purpose: 'kitchen physics',
    base: { source: 'hub', id: 'unsloth/Llama-3.2-1B', label: 'Llama-3.2-1B' },
    data: [{ source: 'local', id: '/data/q.jsonl', label: 'q.jsonl', path: '/data/q.jsonl' }], tools: [],
    method: 'qlora', format: 'gguf', quantization: 'Q4_K_M', parameters_b: 1.2, epochs: 2, context: 512,
    learning_rate: 1e-5, trained_path: stage === 'draft' ? '' : '/lab/kitchen.gguf', trained_there: stage !== 'testing',
    trained_bytes: 9e8, stage: stage, stage_text: stage, started_at: 1, finished_at: 0,
    missing: stage === 'draft' ? ['data'] : [], export_bytes: 8e8,
    fit: { possible: false, needed: 9e9, have: 6e9, note: '', known: true } }, more || {});
};
state.recipes = { memory: 6e9, recipes: [aRecipe('draft'), aRecipe('training'), aRecipe('testing'), aRecipe('finished')] };
state.run = { phase: 'running', recipe: 'kitchen-training', name: 'Kitchen', label: 'training  step 12 of 40',
              percent: 0.3, step: 12, total: 40, loss: 1.8, curve: [2.4, 2.1, 1.9, 1.8], device: 'RTX 4070',
              records: 1200, trainable: 4200000, seconds_left: 600, seconds: 90, error: '', hint: '',
              notes: ['no converter here'], log: [], log_file: '', produced: '' };
)JS";

/// The whole page's scripts, loaded with no browser under them.
class Page {
public:
    Page() : ctx_(JSGlobalContextCreate(nullptr)) {
        run(kNoBrowser);
        const std::vector<std::string> scripts = page_scripts();
        // All but the last, which is the one line that starts the page and
        // so the one that would go looking for a document.
        for (std::size_t i = 0; i + 1 < scripts.size() && error_.empty(); ++i) {
            run(scripts[i]);
        }
    }
    ~Page() { JSGlobalContextRelease(ctx_); }
    Page(const Page&)            = delete;
    Page& operator=(const Page&) = delete;

    const std::string& load_error() const { return error_; }

    /// Evaluate and return as text; "threw: ..." when it threw.
    std::string eval(const std::string& expression) {
        const Str  script(expression);
        JSValueRef thrown = nullptr;
        JSValueRef value  = JSEvaluateScript(ctx_, script, nullptr, nullptr, 0, &thrown);
        return thrown != nullptr ? "threw: " + to_text(thrown) : to_text(value);
    }

private:
    void run(const std::string& source) {
        const std::string result = eval(source);
        if (result.rfind("threw: ", 0) == 0) {
            error_ = result;
        }
    }

    std::string to_text(JSValueRef value) const {
        JSValueRef  thrown = nullptr;
        JSStringRef text   = JSValueToStringCopy(ctx_, value, &thrown);
        if (text == nullptr) {
            return "<unconvertible>";
        }
        const Str held(text);
        return held.utf8();
    }

    JSGlobalContextRef ctx_;
    std::string        error_;
};

Page& page() {
    static Page loaded;
    return loaded;
}

/// Draw `expression` and say what is wrong with the markup, or "ok".
///
/// Not a validator. It checks the two mistakes a template literal makes
/// easily and a browser hides completely: an interpolation that came out as
/// the word "undefined", and a container that was opened and not closed --
/// which a browser repairs by swallowing whatever came after it.
std::string drawn(const std::string& expression) {
    return page().eval(
        "(function () { var html; try { html = " + expression + "; }"
        " catch (e) { return 'threw: ' + e + (e.stack ? ' @ ' + e.stack.split('\\n')[0] : ''); }"
        " if (typeof html !== 'string') return 'not a string: ' + typeof html;"
        " if (html.indexOf('undefined') >= 0) return 'says undefined near: '"
        "   + html.substr(Math.max(0, html.indexOf('undefined') - 80), 120);"
        " if (html.indexOf('NaN') >= 0) return 'says NaN near: '"
        "   + html.substr(Math.max(0, html.indexOf('NaN') - 80), 120);"
        // Parts of a line are set apart by space, not by a dot between them.
        " var dot = html.search(/\\s\\u00b7\\s/);"
        " if (dot >= 0) return 'a dot between words near: ' + html.substr(Math.max(0, dot - 60), 120);"
        " var tags = ['div', 'button', 'span', 'select', 'details', 'form', 'label', 'aside'];"
        " for (var i = 0; i < tags.length; i++) {"
        "   var opened = (html.match(new RegExp('<' + tags[i] + '[\\\\s>]', 'g')) || []).length;"
        "   var closed = (html.match(new RegExp('</' + tags[i] + '>', 'g')) || []).length;"
        "   if (opened !== closed) return tags[i] + ': ' + opened + ' opened, ' + closed + ' closed';"
        " }"
        " return 'ok'; })()");
}

/// Does `expression` evaluate to something containing `needle`?
bool has(const std::string& expression, const std::string& needle) {
    const std::string got = js().eval(expression);
    if (got.find(needle) == std::string::npos) {
        std::printf("      expression: %s\n      wanted:     %s\n      got:        %s\n",
                    expression.c_str(), needle.c_str(), got.c_str());
        return false;
    }
    return true;
}

/// A JS string literal, single-quoted, with the characters that would end it
/// escaped. The tests below are full of backslashes and quotes.
std::string lit(const std::string& text) {
    std::string out = "'";
    for (const char ch : text) {
        switch (ch) {
            case '\'': out += "\\'";  break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            default:   out += ch;     break;
        }
    }
    return out + "'";
}

std::string highlight(const std::string& code, const std::string& lang) {
    return "highlight(" + lit(code) + ", " + lit(lang) + ")";
}

}  // namespace

TEST(render_js_loads_in_javascriptcore) {
    CHECK(js().load_error().empty());
    if (!js().load_error().empty()) {
        std::printf("      %s\n", js().load_error().c_str());
    }
    CHECK_EQ(js().eval("typeof highlight"), "function");
    CHECK_EQ(js().eval("typeof markdown"), "function");
    CHECK_EQ(js().eval("typeof diffLines"), "function");
}

TEST(every_script_in_the_page_parses) {
    // Built, not run. Parsing is the half that fails silently: a syntax
    // error in one of the page's files reaches the user as a window with
    // nothing in it and nothing in the log.
    const std::vector<std::string> scripts = page_scripts();
    // The error handler, render.js, base.js, the shell, the attachments, the
    // views and the preview, and the line that starts them.
    CHECK(scripts.size() >= 12);
    for (const std::string& script : scripts) {
        const std::string expression =
            "(function(){ try { new Function(" + lit(script) + "); return 'parsed'; }"
            "catch (e) { return String(e); } })()";
        const std::string result = js().eval(expression);
        CHECK_EQ(result, "parsed");
        if (result != "parsed") {
            std::printf("      in the script that begins: %.70s\n", script.c_str());
        }
    }
}

// --- the views -----------------------------------------------------------
//
// Each is a function from the state to a string, so each can be called here
// with no window. What that catches is the kind of mistake that otherwise
// waits for somebody to open the one screen it is on.

TEST(the_page_loads_with_no_browser_under_it) {
    CHECK(page().load_error().empty());
    if (!page().load_error().empty()) {
        std::printf("      %s\n", page().load_error().c_str());
    }
    for (const char* view : {"chat", "create", "history", "settings"}) {
        CHECK_EQ(page().eval(std::string("typeof views.") + view), "function");
    }
    // Every prompt is worked in one loop, in Chat: there is no view for a
    // cook or a build, and nothing draws one.
    CHECK_EQ(page().eval("typeof views.cook"), "undefined");
    CHECK_EQ(page().eval("typeof views.build"), "undefined");
    CHECK_EQ(page().eval("typeof buildTurnView"), "undefined");
    CHECK_EQ(page().eval("typeof cookBody"), "undefined");
}

TEST(every_view_draws_before_anything_has_been_fetched) {
    // The state the page is in for its first frame: no snapshot worth the
    // name, no config, nothing fetched. Every view has to have something to
    // say in it, because every view can be the first one drawn.
    CHECK_EQ(drawn("topView()"), "ok");
    for (const char* view : {"chat", "create", "history", "settings", "models"}) {
        const std::string result = drawn(std::string("views.") + view + "()");
        CHECK_EQ(result, "ok");
    }
    // A pane chosen with no folder to show is the conversation.
    for (const char* pane : {"chat", "code", "source", "preview"}) {
        CHECK_EQ(drawn(std::string("(state.chatPane = '") + pane + "', views.chat())"), "ok");
        CHECK(page().eval("views.chat()").find("id=\"transcript\"") != std::string::npos);
    }
    page().eval("state.chatPane = 'chat'");
    // No project is no longer a wall: the box is open, because a conversation
    // with none open gets a scratch folder of its own -- and opening a project
    // is the side menu's, not the top bar's.
    CHECK(page().eval("topView()").find("open-project") == std::string::npos);
    CHECK(page().eval("views.chat()").find("id=\"prompt\"") != std::string::npos);
}

TEST(the_models_tab_draws_a_search_a_choice_and_downloads) {
    const std::string set = page().eval(R"(
      state.market = { query: 'qwen', format: 'gguf', sort: 'likes', loading: false, more: false,
        error: '', asked: 1, next: 'https://huggingface.co/api/models?cursor=x', option: 'Q4_K_M',
        selected: 'unsloth/Qwen3.8-27B-GGUF', readme: '# Qwen\n\nA <b>model</b>. $E=mc^2$',
        results: [
          { id: 'unsloth/Qwen3.8-27B-GGUF', author: 'unsloth', name: 'Qwen3.8-27B-GGUF', downloads: 5751118,
            likes: 5294, updated: '2026-08-20T12:04:25.000Z', params_b: 27.3, vision: true, tools: true,
            reasoning: true, gated: false, base_model: 'Qwen/Qwen3.8-27B', logo: 'Qwen' },
          { id: 'x/<script>-GGUF', author: 'x', name: '<script>-GGUF', downloads: 0, likes: 0, updated: '',
            params_b: 0, vision: false, tools: false, reasoning: false, gated: true, base_model: '', logo: 'x' } ],
        detail: { id: 'unsloth/Qwen3.8-27B-GGUF', author: 'unsloth', name: 'Qwen3.8-27B-GGUF', format: 'gguf',
          downloads: 5751118, likes: 5294, updated: '2026-08-20T12:04:25.000Z', params_b: 27.3, logo: 'Qwen',
          architecture: 'qwen35', context: 262144, license: 'apache-2.0', base_model: 'Qwen/Qwen3.8-27B',
          vision: true, tools: true, reasoning: true, gated: false,
          machine: { vram: 4e10, ram: 5e10, gpus: 3, apple: false },
          options: [
            { name: 'Q4_K_M', repo: 'unsloth/Qwen3.8-27B-GGUF', bytes: 17e9, files: 2, fit: 'gpu', here: false, recommended: true },
            { name: 'Q8_0', repo: 'unsloth/Qwen3.8-27B-GGUF', bytes: 3e10, files: 2, fit: 'partial', here: true },
            { name: 'BF16', repo: 'unsloth/Qwen3.8-27B-GGUF', bytes: 6e10, files: 3, fit: 'large', here: false } ] } };
      state.snapshot.downloads = [
        { id: 'unsloth/Qwen3.8-27B-GGUF:Q4_K_M', repo: 'unsloth/Qwen3.8-27B-GGUF', option: 'Q4_K_M', format: 'gguf',
          folder: '/m/unsloth/Qwen3.8-27B-GGUF', total: 17e9, done: 4e9, rate: 5e7, state: 'running', error: '' },
        { id: 'a/b:Q2_K', repo: 'a/b', option: 'Q2_K', format: 'gguf', folder: '/m/a/b', total: 1e9, done: 2e8,
          rate: 0, state: 'failed', error: 'not enough space: 1 GB needed, 0 B free' } ];
      state.menu = 'market-option';
      state.logos = { qwen: { image: 'data:image/png;base64,iVBORw0KGgo=', light: false } };
      'set')");
    CHECK_EQ(set, std::string("set"));
    CHECK_EQ(drawn("views.models()"), "ok");
    const std::string html = page().eval("views.models()");
    // Qwen's logo beside its GGUF, in the list and over the README; an
    // initial in the same square where none has come.
    std::size_t logos = 0;
    for (std::size_t at = html.find("<img class=\"logo\" src=\"data:image/png;base64,iVBORw0KGgo=\"");
         at != std::string::npos; at = html.find("<img class=\"logo\"", at + 1)) {
        ++logos;
    }
    CHECK_EQ(logos, std::size_t{2});
    CHECK(html.find("<span class=\"logo\" aria-hidden=\"true\">X</span>") != std::string::npos);
    // The choice, whether it will run, and what is on its way.
    CHECK(html.find("Fits on GPU") != std::string::npos);
    CHECK(html.find("Partial offload") != std::string::npos);
    CHECK(html.find("Too large") != std::string::npos);
    CHECK(html.find("Most likes") != std::string::npos);
    CHECK(html.find("data-act=\"market-cancel\"") != std::string::npos);
    CHECK(html.find("not enough space") != std::string::npos);
    CHECK(html.find("title=\"Suggested\"") != std::string::npos);
    // A name from the hub is text, and a README's HTML is not markup.
    CHECK(html.find("<script>-GGUF") == std::string::npos);
    CHECK(html.find("&lt;script&gt;-GGUF") != std::string::npos);
    CHECK(html.find("<b>model</b>") == std::string::npos);
    // Nothing is lacking for one llama.cpp runs.
    CHECK(html.find("data-page=\"runtimes\"") == std::string::npos);
    // The formats are a menu, each with what it takes that nothing runs yet.
    page().eval(R"(state.marketFormats = { formats: [
        { id: 'gguf', name: 'GGUF', lacks: '', installable: false },
        { id: 'mlx', name: 'MLX', lacks: 'MLX needs a Mac', installable: false },
        { id: 'safetensors', name: 'Safetensors', lacks: 'Needs a runtime', installable: true } ] };
      state.menu = 'market-format'; 'set')");
    const std::string formats = page().eval("views.models()");
    CHECK(formats.find("data-act=\"market-format-menu\"") != std::string::npos);
    CHECK(formats.find("data-value=\"safetensors\"") != std::string::npos);
    CHECK(formats.find("Needs a runtime") != std::string::npos);
    CHECK(formats.find("MLX needs a Mac") != std::string::npos);
    // One that nothing here runs can be downloaded all the same, and says
    // what it takes, with the way there where installing it is all it takes.
    page().eval(R"(state.menu = null; market().detail.format = 'safetensors'; market().option = 'AWQ';
      market().detail.options = [
        { name: 'BF16', repo: 'a/b', bytes: 6e9, files: 3, fit: 'gpu', here: false, lacks: '', installable: false },
        { name: 'AWQ', repo: 'a/b-AWQ', bytes: 2e9, files: 3, fit: 'gpu', here: false, lacks: 'Needs vLLM or SGLang',
          installable: true },
        { name: 'NVFP4', repo: 'a/b-NVFP4', bytes: 2e9, files: 3, fit: 'none', here: false, lacks: 'Linux only',
          installable: false } ]; 'set')");
    const std::string needs = page().eval("views.models()");
    CHECK(needs.find("Needs vLLM or SGLang") != std::string::npos);
    CHECK(needs.find("data-act=\"settings-page\" data-page=\"runtimes\"") != std::string::npos);
    CHECK(needs.find("data-act=\"market-download\"") != std::string::npos);
    CHECK(needs.find("<span class=\"tag\">Safetensors</span>") != std::string::npos);
    page().eval("market().option = 'NVFP4'; 'set'");
    const std::string never = page().eval("views.models()");
    CHECK(never.find("Linux only") != std::string::npos);
    CHECK(never.find("Not here") != std::string::npos);
    CHECK(never.find("data-page=\"runtimes\"") == std::string::npos);
    page().eval("state.market = null; state.menu = null; state.snapshot.downloads = []; state.logos = null;"
                " state.marketFormats = null; 'reset'");
}

TEST(logos_are_asked_for_after_the_list_two_at_a_time_and_drawn_when_they_come) {
    const std::string started = page().eval(R"JS(
      (function () {
        window.__keptCall = call; window.__keptRender = render;
        window.__asked = []; window.__answers = {};
        render = function () {};
        call = function (method, params) {
          if (method !== 'market.logo') return Promise.resolve({});
          window.__asked.push(params.id);
          return new Promise(function (ok, fail) { window.__answers[params.id] = { ok: ok, fail: fail }; });
        };
        state.logos = {};
        askLogos([{ id: 'unsloth/a-GGUF', logo: 'Qwen' }, { id: 'bartowski/b-GGUF', logo: 'Qwen' },
                  { id: 'google/c', logo: 'google' }, { id: 'x/d', logo: 'x' }, { id: 'bad', logo: '' }]);
        return 'started';
      })())JS");
    CHECK_EQ(started, "started");
    // Once for each owner, two at a time, in the order the list shows them.
    CHECK_EQ(page().eval("JSON.stringify(window.__asked)"), R"(["unsloth/a-GGUF","google/c"])");
    // A repository opened meanwhile goes ahead of what was waiting.
    page().eval("askLogos([{ id: 'z/f', logo: 'Zeta' }, { id: 'x/d', logo: 'x' }])");
    CHECK_EQ(page().eval("JSON.stringify(logoQueue.map(function (q) { return q.key; }))"), R"(["zeta","x"])");
    // One comes: it is drawn, and the next is asked for.
    page().eval("window.__answers['unsloth/a-GGUF'].ok({ owner: 'Qwen', image: 'data:image/png;base64,iVBORw0KGgo=' })");
    CHECK_EQ(page().eval("JSON.stringify(window.__asked)"), R"(["unsloth/a-GGUF","google/c","z/f"])");
    CHECK(page().eval("repoLogo({ id: 'bartowski/b-GGUF', author: 'bartowski', logo: 'Qwen' })")
              .find("<img class=\"logo\" src=\"data:image/png;base64,iVBORw0KGgo=\"") != std::string::npos);
    // None: the initial stays. A failure: forgotten, to be asked again.
    page().eval("window.__answers['google/c'].ok({ owner: 'google', image: '' })");
    page().eval("window.__answers['z/f'].fail(new Error('Hugging Face could not be reached'))");
    CHECK_EQ(page().eval("repoLogo({ id: 'google/c', author: 'google', logo: 'google' })"),
             "<span class=\"logo\" aria-hidden=\"true\">G</span>");
    CHECK_EQ(page().eval("String('zeta' in state.logos)"), "false");
    CHECK_EQ(page().eval("JSON.stringify(window.__asked)"), R"(["unsloth/a-GGUF","google/c","z/f","x/d"])");
    // A light logo on nothing goes on the dark square rather than on white.
    CHECK(page().eval("(state.logos.recursivesi = { image: 'data:image/webp;base64,UklGRg==', light: true },"
                      " repoLogo({ id: 'unsloth/flint-GGUF', author: 'unsloth', logo: 'RecursiveSI' }))")
              .find("<img class=\"logo on-dark\"") != std::string::npos);
    page().eval("window.__answers['x/d'].ok({ owner: 'x', image: '' })");
    // A repository known only by its id, as a benchmark's model is: asked for
    // by that, and drawn by whose the core says it is.
    page().eval("askLogos([{ id: 'bench/Only-GGUF' }])");
    CHECK_EQ(page().eval("repoLogo({ id: 'bench/Only-GGUF' })"), "<span class=\"logo\" aria-hidden=\"true\">B</span>");
    page().eval("window.__answers['bench/Only-GGUF'].ok({ owner: 'Meta-Llama', image: 'data:image/png;base64,AAAA' })");
    CHECK(page().eval("repoLogo({ id: 'bench/only-gguf' })").find("src=\"data:image/png;base64,AAAA\"") != std::string::npos);
    CHECK_EQ(page().eval("String(state.logos['meta-llama'].image)"), "data:image/png;base64,AAAA");
    CHECK_EQ(page().eval("String('@bench/only-gguf' in state.logos)"), "false");
    // A repository with a picture of its own is asked for by itself, beside
    // its owner's other repositories, and drawn with it.
    page().eval("askLogos([{ id: 'dealignai/Bonsai-GGUF', logo: 'dealignai/Bonsai-GGUF' },"
                "  { id: 'dealignai/Plain-GGUF', logo: 'Qwen' }])");
    CHECK_EQ(page().eval("repoLogo({ id: 'dealignai/Bonsai-GGUF', author: 'dealignai', logo: 'dealignai/Bonsai-GGUF' })"),
             "<span class=\"logo\" aria-hidden=\"true\">D</span>");
    page().eval("window.__answers['dealignai/Bonsai-GGUF'].ok({ owner: 'dealignai/Bonsai-GGUF', image: 'data:image/png;base64,BBBB' })");
    CHECK(page().eval("repoLogo({ id: 'dealignai/Bonsai-GGUF', author: 'dealignai', logo: 'dealignai/Bonsai-GGUF' })")
              .find("src=\"data:image/png;base64,BBBB\"") != std::string::npos);
    CHECK(page().eval("repoLogo({ id: 'dealignai/Plain-GGUF', author: 'dealignai', logo: 'Qwen' })")
              .find("src=\"data:image/png;base64,iVBORw0KGgo=\"") != std::string::npos);
    CHECK_EQ(page().eval("String(logosAsking)"), "0");
    page().eval("(call = window.__keptCall, render = window.__keptRender, state.logos = null,"
                " delete logoOwners['bench/only-gguf'])");
}

TEST(a_readme_is_tidied_into_what_the_page_draws) {
    const std::string out = page().eval(
        "tidyReadme('\\n---\\nlicense: mit\\n---\\n\\n[![logo](a.png)](https://x)\\n"
        "    Indented by its HTML\\n  - a nested item\\n> [!NOTE]\\n> Said.\\n<img src=x onerror=alert(1)>')");
    // Front matter after a blank line, a link with only a picture in it, and
    // the HTML: gone.
    CHECK(out.find("license") == std::string::npos);
    CHECK(out.find("[](") == std::string::npos);
    CHECK(out.find("<img") == std::string::npos);
    // Indentation the HTML gave is not a code block; a nested item keeps it.
    CHECK(out.find("\nIndented by its HTML") != std::string::npos || out.rfind("Indented by its HTML", 0) == 0);
    CHECK(out.find("  - a nested item") != std::string::npos);
    CHECK(out.find("> **Note**") != std::string::npos);

    // A tag over several lines, as LiquidAI's picture is, goes whole; the
    // same in a code block stays, and so does a less-than in a sentence.
    const std::string spread = page().eval(
        "tidyReadme('<img\\nsrc=\"https://x/a.png\"\\nalt=\"Liquid AI\"\\n/>\\n\\nTry LFM\\n"
        "```html\\n<img\\nsrc=\"b.png\">\\n```\\nWhen x<y it is smaller')");
    CHECK(spread.find("src=\"https://x/a.png\"") == std::string::npos);
    CHECK(spread.find("Liquid AI") == std::string::npos);
    CHECK(spread.rfind("Try LFM", 0) == 0);
    CHECK(spread.find("<img\nsrc=\"b.png\">") != std::string::npos);
    CHECK(spread.find("When x<y it is smaller") != std::string::npos);
}

TEST(every_view_draws_a_session_with_everything_in_it) {
    const std::string loaded = page().eval(kBusyState);
    CHECK(loaded.rfind("threw: ", 0) != 0);
    if (loaded.rfind("threw: ", 0) == 0) {
        std::printf("      %s\n", loaded.c_str());
    }
    CHECK_EQ(drawn("topView()"), "ok");
    CHECK_EQ(drawn("sideView()"), "ok");
    for (const char* view : {"chat", "create", "history"}) {
        const std::string result = drawn(std::string("views.") + view + "()");
        CHECK_EQ(result, "ok");
    }
    // A project is open: every pane beside the conversation draws.
    for (const char* pane : {"code", "source", "preview", "chat"}) {
        CHECK_EQ(drawn(std::string("(state.chatPane = '") + pane + "', views.chat())"), "ok");
    }
    for (const char* settings_page : {"general", "experts", "providers", "generation", "hardware",
                                      "runtimes", "training", "tools", "about"}) {
        const std::string result = drawn(std::string("(state.settingsPage = '") + settings_page
                                         + "', views.settings())");
        CHECK_EQ(result, "ok");
        if (result != "ok") {
            std::printf("      on the %s page\n", settings_page);
        }
    }
    // One recipe at each stage, opened.
    for (const char* stage : {"draft", "training", "testing", "finished"}) {
        const std::string result = drawn(std::string("(state.open.recipe = 'kitchen-") + stage
                                         + "', views.create())");
        CHECK_EQ(result, "ok");
    }
    CHECK_EQ(drawn("views.history()"), "ok");
}

TEST(the_top_bar_says_which_folder_the_chat_works_in) {
    const std::string top = page().eval("topView()");
    // The path, but not a button: opening a project is the side menu's.
    CHECK(top.find("class=\"project-path\"") != std::string::npos);
    CHECK(top.find("~/work/demo") != std::string::npos);
    // And opens it in the desktop's file browser; which folder is the window's to say.
    CHECK(top.find("data-act=\"show-folder\"") != std::string::npos);
    CHECK(top.find("open-project") == std::string::npos);
    CHECK(top.find("data-act=\"shelf-toggle\"") != std::string::npos);
    // A new chat, before its first message makes its folder: where it will go.
    const std::string fresh = page().eval(
        "(() => { const was = state.snapshot.project;"
        " state.snapshot.project = { open: false, scratch_display: '~/.crucible/Scratchpad' };"
        " const out = topView(); state.snapshot.project = was; return out; })()");
    CHECK(fresh.find(">~/.crucible/Scratchpad<") != std::string::npos);
    // And that there is a newer version, on the gear and as a link to it.
    CHECK(top.find("9.9.9 is available") != std::string::npos);
    CHECK(top.find("update-link") != std::string::npos);
    // Four tabs, in order, and no Build among them: a message asking for
    // software is worked in the chat like any other.
    const std::string tabs = page().eval(
        "Array.from(topView().matchAll(/data-act=\"view\" data-view=\"([a-z]+)\"/g)).map(m => m[1]).join(',')");
    CHECK_EQ(tabs, std::string("chat,create,models,bench"));
    CHECK_EQ(page().eval("TABS.map(t => t[1]).join(' ')"), std::string("Chat Create Models Bench"));
    // Ctrl+1 to 4 follow them.
    CHECK_EQ(page().eval("(function () { var was = enter, got = [];"
                         " enter = function (view) { got.push(view); };"
                         " ['1', '2', '3', '4', '5'].forEach(function (key) {"
                         "   shortcuts({ ctrlKey: true, key: key, preventDefault: function () {} }); });"
                         " enter = was; return got.join(','); })()"),
             std::string("chat,create,models,bench"));
}

TEST(a_newer_version_is_one_button_away_where_it_can_be_installed) {
    const std::string about = page().eval(
        "(() => { state.about.update.installable = true; state.settingsPage = 'about';"
        " const out = views.settings(); state.about.update.installable = false; return out; })()");
    CHECK(about.find("data-act=\"update-install\"") != std::string::npos);
    CHECK(about.find("Update now") != std::string::npos);
    // Built from source: the command to paste instead.
    const std::string source = page().eval("(state.settingsPage = 'about', views.settings())");
    CHECK(source.find("update-install") == std::string::npos);
    CHECK(source.find("crucible --update") != std::string::npos);
    // On its way: how far, and the button cannot be pressed twice.
    const std::string going = page().eval(
        "(() => { state.about.update.installable = true;"
        " state.updating = { phase: 'downloading', done: 1048576, total: 4194304 };"
        " const out = views.settings(); state.updating = null; state.about.update.installable = false;"
        " return out; })()");
    CHECK(going.find("Downloading 1.0 MB of 4.0 MB") != std::string::npos);
    CHECK(going.find("data-act=\"update-install\" disabled") != std::string::npos);
}

TEST(an_expert_can_be_edited_from_its_card) {
    const std::string page_ = page().eval("(state.settingsPage = 'experts', views.settings())");
    CHECK(page_.find("data-act=\"expert-edit\" data-id=\"physics\"") != std::string::npos);
    // The dialog opens with what the seat says now.
    const std::string dialog = page().eval(
        "(() => { const was = state.config.experts; state.config.experts = [{ id: 'physics', name: 'Physics',"
        " tag: 'PHYS', blurb: 'forces', keywords: ['force', 'field'], examples: ['Why do things fall?'] }];"
        " actions['expert-edit']({ dataset: { id: 'physics' } }); const out = modalView(state.modal);"
        " state.config.experts = was; closeModal(); return out; })()");
    CHECK(dialog.find("Edit Physics") != std::string::npos);
    CHECK(dialog.find("value=\"force, field\"") != std::string::npos);
    CHECK(dialog.find("Why do things fall?") != std::string::npos);
    CHECK(dialog.find("data-act=\"ee-save\"") != std::string::npos);
    // And a rename redraws the replies it answered, which are kept by signature.
    const std::string before = page().eval("turnsView(state.snapshot.turns, 0)");
    const std::string after = page().eval(
        "(() => { const e = state.snapshot.experts.find((x) => x.id === 'physics'); const was = e.name;"
        " e.name = 'Mechanics'; const out = turnsView(state.snapshot.turns, 0); e.name = was; return out; })()");
    CHECK(before.find("◆ Physics") != std::string::npos);
    CHECK(after.find("◆ Mechanics") != std::string::npos);
}

TEST(nothing_in_the_page_can_widen_it_past_the_window) {
    // A load's status and a chat's folder in the top bar, in a narrow window,
    // made the page's one column grow past the window, and everything on its
    // right went off the edge with it. Nothing here can measure a layout, so
    // what stops it is pinned in the stylesheet instead.
    std::ifstream in(std::filesystem::path(CRUCIBLE_SOURCE_DIR) / "ui" / "style.css");
    const std::string css((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(css.find("grid-template-rows: auto 1fr; grid-template-columns: minmax(0, 1fr); }") != std::string::npos);
    CHECK(css.find("body > * { min-width: 0; }") != std::string::npos);
    // And the composer beside the conversation gives way the same way.
    CHECK(css.find(".talk > * { min-width: 0; }") != std::string::npos);
    CHECK(css.find(".box-bar .menu-wrap { min-width: 0; }") != std::string::npos);
}

TEST(the_trusted_folders_can_be_cleared_from_about) {
    // Only when there are some to clear.
    const std::string with_some = page().eval(
        "(() => { const was = state.about.trusted; state.about.trusted = ['/home/me/work'];"
        " state.settingsPage = 'about'; const out = views.settings(); state.about.trusted = was; return out; })()");
    CHECK(with_some.find("data-act=\"trust-clear\">Clear trusted folders") != std::string::npos);
    const std::string with_none = page().eval(
        "(() => { const was = state.about.trusted; state.about.trusted = [];"
        " state.settingsPage = 'about'; const out = views.settings(); state.about.trusted = was; return out; })()");
    CHECK(with_none.find("data-act=\"trust-clear\" disabled") != std::string::npos);
}

TEST(the_pre_releases_box_sits_by_the_version_check_and_asks_again_when_ticked) {
    // Beside "Check for new versions", off as the configuration has it.
    const std::string about = page().eval("(state.settingsPage = 'about', views.settings())");
    const std::size_t check = about.find("Check for new versions");
    const std::size_t box   = about.find("data-path=\"ui.prereleases\"");
    CHECK(check != std::string::npos);
    CHECK(box != std::string::npos && box > check);
    CHECK(about.find("data-change=\"update-channel\"") != std::string::npos);
    CHECK(about.find("> Pre-releases</label>") != std::string::npos);
    CHECK(about.find("data-change=\"update-channel\" checked") == std::string::npos);
    CHECK_EQ(drawn("(state.settingsPage = 'about', views.settings())"), "ok");

    // Ticked: saved, and asked again at once, since what the last check found
    // was the newest release and not the newest of everything.
    const auto tick = [](bool checks, bool on) {
        page().eval(R"JS(
          (function (checks, on) {
            window.__calls = [];
            window.__kept = { call: call, render: render, config: state.config, about: state.about };
            render = function () {};
            call = function (method, params) {
              window.__calls.push([method, params]);
              if (method === 'config') {
                return Promise.resolve(Object.assign({}, window.__kept.config,
                                                     { ui: { check_updates: checks, prereleases: on } }));
              }
              if (method === 'about') return Promise.resolve(window.__kept.about);
              return Promise.resolve({});
            };
            actions['update-channel']({ type: 'checkbox', checked: on, dataset: { path: 'ui.prereleases' },
                                        getAttribute: function () { return null; } });
          }))JS" + std::string("(") + (checks ? "true" : "false") + ", " + (on ? "true" : "false") + ")");
        // Read in an evaluation of its own: the calls after the first are
        // made as the promises before them settle, once the one above ends.
        return page().eval("window.__calls.map(function (c) { return c[0]; }).join(',') + ' '"
                           " + JSON.stringify(window.__calls[0][1])");
    };
    const auto restore = [] {
        page().eval("(function (k) { call = k.call; render = k.render; state.config = k.config; state.about = k.about; })"
                    "(window.__kept)");
    };
    CHECK_EQ(tick(true, true), std::string(R"(config.set,config,update.check,about {"ui":{"prereleases":true}})"));
    // Drawn ticked once the configuration says so.
    CHECK(page().eval("views.settings()").find("data-change=\"update-channel\" checked") != std::string::npos);
    restore();
    // Checking turned off: nothing is asked of GitHub, and the page is read
    // again, which knows the last answer is no longer this box's.
    CHECK_EQ(tick(false, false), std::string(R"(config.set,config,about {"ui":{"prereleases":false}})"));
    restore();
}

TEST(an_unlabeled_block_is_colored_in_the_language_its_code_is_in) {
    // What gpt-oss sent for "a quick python script": the shebang above the
    // fence, and a fence that names no language. Both drew as gray text.
    const std::string drawn = page().eval(
        "markdown('#!/usr/bin/env python3\\n```\\ndef main():\\n    n = int(input())\\n"
        "    for _ in range(n):\\n        print(\"Hello World\")\\n\\n"
        "if __name__ == \"__main__\":\\n    main()\\n```')");
    CHECK(drawn.find(">python<") != std::string::npos);        // the block's header
    CHECK(drawn.find("#!/usr/bin/env python3") != std::string::npos);
    CHECK(drawn.find("<p>#!") == std::string::npos);            // not a paragraph above it
    CHECK(drawn.find("class=\"tok-") != std::string::npos);   // and colored
    // Each of these is plainly one language.
    const char* const cases[][2] = {
        {"fn main() {\\n    println!(\"hi\");\\n}", "rust"},
        {"#include <stdio.h>\\nint main(void) { return 0; }", "c++"},
        {"const x = 1;\\nconsole.log(x);", "javascript"},
        {"SELECT name FROM users;", "sql"},
        {"{\"a\": 1}", "json"},
    };
    for (const auto& one : cases) {
        const std::string out = page().eval(std::string("markdown('```\\n") + one[0] + "\\n```')");
        CHECK(out.find(std::string(">") + one[1] + "<") != std::string::npos);
        if (out.find(std::string(">") + one[1] + "<") == std::string::npos) {
            std::printf("      wanted %s for %s\n", one[1], one[0]);
        }
    }
    // And prose in a block stays text.
    CHECK(page().eval("markdown('```\\nThe answer is four.\\n```')").find(">text<") != std::string::npos);
}

TEST(what_crucible_is_fetching_is_shown_above_the_empty_chat) {
    const std::string drawn = page().eval(
        "(() => { const was = state.snapshot; state.snapshot = Object.assign({}, was, {turns: [],"
        " setup: {running: true, items: ["
        "  {id: 'python', label: 'Python 3.14.9', state: 'done', detail: '', download: 76270309},"
        "  {id: 'runtime-cuda', label: 'CUDA runtime', state: 'working', detail: 'downloading',"
        "   progress: 0.4, download: 0},"
        "  {id: 'trainer', label: 'Training environment (cuda)', state: 'waiting', detail: '',"
        "   download: 3000000000}]}});"
        " const out = views.chat(); state.snapshot = was; return out; })()");
    CHECK(drawn.find("Setting up") != std::string::npos);
    CHECK(drawn.find("Python 3.14.9") != std::string::npos);
    CHECK(drawn.find("width:40%") != std::string::npos);        // measured, so a bar
    CHECK(drawn.find("Try again") == std::string::npos);        // nothing failed
    CHECK(drawn.find("data-act=\"setup-stop\"") != std::string::npos);   // but it can be stopped
    CHECK(drawn.find("Ask anything") != std::string::npos);     // and the box still works

    // Stopped halfway: it stays up, says so, and carries on when asked.
    const std::string stopped = page().eval(
        "(() => { const was = state.snapshot; state.snapshot = Object.assign({}, was, {turns: [],"
        " setup: {running: false, items: ["
        "  {id: 'python', label: 'Python 3.14.9', state: 'stopped', detail: '', download: 76270309},"
        "  {id: 'trainer', label: 'Training environment (cuda)', state: 'waiting', detail: '',"
        "   download: 3000000000}]}});"
        " const out = views.chat(); state.snapshot = was; return out; })()");
    CHECK(stopped.find(">Stopped<") != std::string::npos);
    CHECK(stopped.find("data-act=\"setup-retry\">Resume<") != std::string::npos);
    CHECK(stopped.find("setup-stop") == std::string::npos);
    CHECK(page().eval("typeof actions['setup-stop']") == "function");

    const std::string failed = page().eval(
        "(() => { const was = state.snapshot; state.snapshot = Object.assign({}, was, {turns: [],"
        " setup: {running: false, items: ["
        "  {id: 'python', label: 'Python 3.14.9', state: 'failed',"
        "   detail: 'Python could not be downloaded: no route to host', download: 1}]}});"
        " const out = views.chat(); state.snapshot = was; return out; })()");
    CHECK(failed.find("no route to host") != std::string::npos);
    CHECK(failed.find("data-act=\"setup-retry\"") != std::string::npos);

    // Finished, it says nothing.
    CHECK(page().eval("(() => { const was = state.snapshot; state.snapshot = Object.assign({}, was,"
                      " {turns: [], setup: {running: false, items: [{id: 'python', label: 'P',"
                      " state: 'done'}]}}); const out = views.chat(); state.snapshot = was;"
                      " return out; })()").find("Getting Crucible ready") == std::string::npos);
}

TEST(the_chat_is_the_conversation_and_nothing_the_program_says) {
    // Notices go to the side menu's status line -- its hover lists them --
    // and never into the transcript, however many there are.
    const std::string chat = page().eval("views.chat()");
    const std::size_t from = chat.find("id=\"transcript\"");
    const std::size_t to   = chat.find("id=\"jump\"");
    CHECK(from != std::string::npos && to != std::string::npos);
    const std::string transcript = chat.substr(from, to - from);
    CHECK(transcript.find("opened demo") == std::string::npos);
    CHECK(chat.find("class=\"notices\"") == std::string::npos);
    CHECK(page().eval("topView()").find("opened demo") != std::string::npos);
}

TEST(a_delegator_that_would_not_load_says_so_on_the_picker_that_names_it) {
    // The side menu no longer lists the delegator, so the composer's picker,
    // the one thing that names it, says so: in red, why on hover, and why in
    // its menu.
    const std::string picker = page().eval(
        "(() => { state.snapshot.delegator_problem = 'would put 11.8 GB on the 3060'; state.route = '';"
        " state.menu = 'route:chat'; const out = routePicker('chat'); state.menu = '';"
        " delete state.snapshot.delegator_problem; return out; })()");
    CHECK(picker.find("class=\"picker trouble\"") != std::string::npos);
    CHECK(picker.find("would put 11.8 GB on the 3060") != std::string::npos);
    CHECK(picker.find("Routing on keywords") != std::string::npos);
    CHECK(picker.find("mi-note bad") != std::string::npos);
    CHECK(page().eval("routePicker('chat')").find("trouble") == std::string::npos);
    const std::string chat = page().eval("views.chat()");
    CHECK(chat.substr(chat.find("id=\"transcript\"")).find("11.8 GB") == std::string::npos);
}

/// The header above the turn still arriving, in `chat`: from its opening tag
/// to the end of it.
std::string live_header(const std::string& chat) {
    const std::size_t at = chat.find("class=\"who live\"");
    return at == std::string::npos ? std::string() : chat.substr(at, chat.find("</div>", at) - at);
}

TEST(a_load_is_a_ring_with_the_figure_in_it_beside_the_name) {
    // Above the reply still arriving, the expert it went to, 50% loaded.
    const std::string expert = live_header(page().eval("views.chat()"));
    CHECK(expert.find("◆ Physics") != std::string::npos);
    CHECK(expert.find("class=\"ring\"") != std::string::npos);
    CHECK(expert.find(">50%<") != std::string::npos);
    // Turned with the SVG's own transform, about the circle's own center.
    // A CSS rotation put the arc somewhere else in WebKit, half off the ring.
    CHECK(expert.find("transform=\"rotate(-90 16 16)\"") != std::string::npos);
    // While the delegator chooses, it is the delegator, 42% loaded.
    const std::string choosing = live_header(page().eval(
        "(() => { const was = state.snapshot.mood; state.snapshot.mood = 'routing';"
        " const out = views.chat(); state.snapshot.mood = was; return out; })()"));
    CHECK(choosing.find("◆ Delegator") != std::string::npos);
    CHECK(choosing.find(">42%<") != std::string::npos);
    // And choosing with nothing to load, a ring turning beside it.
    const std::string deciding = live_header(page().eval(
        "(() => { const was = [state.snapshot.mood, state.snapshot.delegator_progress];"
        " state.snapshot.mood = 'routing'; delete state.snapshot.delegator_progress; sayAfresh('step');"
        " const out = views.chat(); state.snapshot.mood = was[0]; state.snapshot.delegator_progress = was[1];"
        " return out; })()"));
    CHECK(deciding.find("◆ Delegator") != std::string::npos);
    CHECK(deciding.find("aria-label=\"loading\"") != std::string::npos);
    CHECK(deciding.find("animateTransform") != std::string::npos);
    CHECK(choosing.find("Physics") == std::string::npos);
    // An expert answered somewhere else says where.
    const std::string away = live_header(page().eval(
        "(() => { const was = state.snapshot.linked; state.snapshot.linked = 'claude';"
        " const out = views.chat(); state.snapshot.linked = was; return out; })()"));
    CHECK(away.find("◆ Claude") != std::string::npos);
    CHECK(away.find("answered by Anthropic") != std::string::npos);
    // Its ring turns for as long as the turn is going, with nothing to say.
    CHECK(away.find("animateTransform") != std::string::npos);
}

TEST(what_a_turn_is_doing_holds_still_long_enough_to_be_read) {
    // Each call is one draw: what was going on, and when in milliseconds.
    const auto said = [](const char* key, int now) {
        return page().eval("String(steadily('test', '" + std::string(key) + "', '" + std::string(key) + "' || null, "
                           + std::to_string(now) + "))");
    };
    page().eval("sayAfresh('test')");
    CHECK_EQ(said("reading", 1000), "reading");   // the first at once
    // Steps that are over before they could be read are never said.
    CHECK_EQ(said("calling", 1050), "reading");
    CHECK_EQ(said("reading", 1100), "reading");
    CHECK_EQ(said("thinking", 1150), "reading");
    CHECK_EQ(said("thinking", 1400), "reading");
    CHECK_EQ(said("thinking", 1460), "thinking");
    // Nothing going on, between one step and the next: the last one stays.
    CHECK_EQ(said("", 2000), "thinking");
    CHECK_EQ(said("", 2500), "thinking");
    CHECK_EQ(said("writing", 2600), "thinking");
    CHECK_EQ(said("writing", 2730), "writing");
    // And goes when nothing follows it.
    CHECK_EQ(said("", 4000), "writing");
    CHECK_EQ(said("", 4901), "null");
    // What is being said is the newest of it, so a count goes on counting.
    CHECK_EQ(page().eval("sayAfresh('test'), steadily('test', 'k', 1, 0), String(steadily('test', 'k', 2, 5))"), "2");
    page().eval("sayAfresh('test')");
}

TEST(the_ring_and_the_words_stay_between_the_steps_of_a_turn) {
    // A round is over and the next has not begun: the snapshot names nothing
    // going on, and the line above the reply is as it was.
    const std::string between = page().eval(
        "(() => { const s = state.snapshot, a = s.activity, seat = s.experts.find((e) => e.id === 'physics'), p = seat.phase;"
        " seat.phase = 'active'; sayAfresh('step'); s.activity = {kind: 'think', label: 'Thinking', since: Date.now()};"
        " views.chat(); s.activity = null; const out = views.chat(); s.activity = a; seat.phase = p; return out; })()");
    CHECK(live_header(between).find(">Thinking<") != std::string::npos);
    CHECK(live_header(between).find("class=\"ring\"") != std::string::npos);
    page().eval("sayAfresh('step')");
    // The reply arriving is a step too, though the program names none for it:
    // the line had nothing beside the name until the next one began.
    const std::string answering = page().eval(
        "(() => { const s = state.snapshot, was = [s.activity, s.mood], seat = s.experts.find((e) => e.id === 'physics'), p = seat.phase;"
        " seat.phase = 'active'; sayAfresh('step'); s.activity = null; s.mood = 'talking'; const out = views.chat();"
        " [s.activity, s.mood] = was; seat.phase = p; sayAfresh('step'); return out; })()");
    CHECK(live_header(answering).find(">Answering<") != std::string::npos);
}

TEST(a_live_turn_says_loading_beside_the_name_while_its_seat_loads) {
    // The expert it went to is loading, 50%: that, whatever the turn will do
    // once it is in.
    const std::string loading = live_header(page().eval(
        "(() => { const s = state.snapshot, a = s.activity; s.activity = {kind: 'read', label: 'Reading the prompt',"
        " since: Date.now() - 3000}; const out = views.chat(); s.activity = a; return out; })()"));
    CHECK(loading.find("◆ Physics") != std::string::npos);
    CHECK(loading.find(">Loading<") != std::string::npos);
    CHECK(loading.find(">50%<") != std::string::npos);
    CHECK(loading.find(">3s<") != std::string::npos);
    CHECK(loading.find("Reading the prompt") == std::string::npos);
    // The delegator choosing, with nothing to load: what it is doing beside
    // its ring.
    const std::string choosing = live_header(page().eval(
        "(() => { const s = state.snapshot, was = [s.mood, s.delegator_progress, s.activity]; s.mood = 'routing';"
        " delete s.delegator_progress; s.activity = {kind: 'route', label: 'Choosing an expert', since: Date.now()};"
        " const out = views.chat(); [s.mood, s.delegator_progress, s.activity] = was; return out; })()"));
    CHECK(choosing.find("◆ Delegator") != std::string::npos);
    CHECK(choosing.find(">Choosing an expert<") != std::string::npos);
    CHECK(choosing.find("animateTransform") != std::string::npos);
    // And the delegator loading, 42%: that, before it chooses.
    const std::string delegator = live_header(page().eval(
        "(() => { const s = state.snapshot, was = [s.mood, s.activity]; s.mood = 'routing'; sayAfresh('step');"
        " s.activity = {kind: 'route', label: 'Choosing an expert', since: Date.now()};"
        " const out = views.chat(); [s.mood, s.activity] = was; return out; })()"));
    CHECK(delegator.find(">Loading<") != std::string::npos);
    CHECK(delegator.find(">42%<") != std::string::npos);
}

TEST(a_model_loading_is_said_in_orange_with_its_load_in_the_top_bar) {
    // Swapping in Physics, half loaded, for a reply: orange, with its ring.
    const std::string top = page().eval("topView()");
    const std::string status = top.substr(top.find("class=\"top-status"));
    CHECK(status.find("class=\"top-status busy\"") == 0);
    CHECK(status.find("class=\"ring\"") < status.find("swapping in Physics"));
    CHECK(status.find(">50%<") < status.find("swapping in Physics"));
    // A load chosen from the box under the conversation, with no reply
    // running: orange all the same.
    const std::string picked = page().eval(
        "(() => { const s = state.snapshot, b = s.busy; s.busy = false; const out = topView(); s.busy = b;"
        " return out; })()");
    CHECK(picked.find("class=\"top-status busy\"") != std::string::npos);
    CHECK(picked.find("class=\"ring\"") != std::string::npos);
    // Waiting for memory, with nothing to measure: the ring turns.
    const std::string waiting = page().eval(
        "(() => { const seat = state.snapshot.experts.find((e) => e.id === 'physics'), p = seat.progress;"
        " seat.progress = -1;"
        " const out = topView(); seat.progress = p; return out; })()");
    CHECK(waiting.find("animateTransform") != std::string::npos);
    // Nothing loading, no ring, and the words as they were.
    const std::string idle = page().eval(
        "(() => { const s = state.snapshot, was = [s.mood, s.busy, s.status]; s.mood = 'idle'; s.busy = false;"
        " s.status = 'ready'; const out = topView(); [s.mood, s.busy, s.status] = was; return out; })()");
    CHECK(idle.find("class=\"top-status\"") != std::string::npos);
    CHECK(idle.find("class=\"ring\"") == std::string::npos);
    CHECK(idle.find("<span class=\"top-text\">ready</span>") != std::string::npos);
}

TEST(the_thinking_can_be_opened_before_it_starts) {
    // A turn still arriving with nothing said yet has the fold at once, from
    // its first moment, and dots in it until the thinking starts.
    const char* const live_turn =
        "(function (open, reasoning, reply) { var turns = state.snapshot.turns, last = turns[turns.length - 1];"
        " var was = [last.reasoning, last.reply]; last.reasoning = reasoning; last.reply = reply;"
        " var key = thoughtKey(turns.length - 1); if (open) thoughtsOpen.add(key); else thoughtsOpen.delete(key);"
        " var out = views.chat(); thoughtsOpen.delete(key); last.reasoning = was[0]; last.reply = was[1];"
        " return out; })";
    const std::string shut = page().eval(std::string(live_turn) + "(false, '', '')");
    // The fold is its arrow alone: no word beside it, the word in its tooltip.
    CHECK(shut.find("<summary title=\"Thinking\" aria-label=\"Thinking\"></summary>") != std::string::npos);
    CHECK(shut.find("<summary>thinking</summary>") == std::string::npos);
    CHECK(shut.find("class=\"waiting\"") == std::string::npos);
    const std::string opened = page().eval(std::string(live_turn) + "(true, '', '')");
    CHECK(opened.find("<span class=\"waiting\">...</span>") != std::string::npos);
    // The thinking itself once it has started.
    const std::string started = page().eval(std::string(live_turn) + "(true, 'weighing the forces', '')");
    CHECK(started.find("weighing the forces") != std::string::npos);
    CHECK(started.find("class=\"waiting\"") == std::string::npos);
    // A model answering without thinking loses the fold with its first word.
    const std::string answered = page().eval(std::string(live_turn) + "(false, '', 'Hello')");
    CHECK(answered.find("aria-label=\"Thinking\"", answered.find("still going")) == std::string::npos);
    // And no word below it in place of the dots any more.
    CHECK(opened.find("body thinking") == std::string::npos);
}

TEST(the_provider_dialog_asks_for_an_address_a_key_and_a_model) {
    const std::string modal = page().eval(
        "modalView({ kind: 'provider', id: '', name: '', preset: '', base_url: '', api_key: '',"
        " model: '', listed: [] })");
    CHECK(modal.find(">Address<") != std::string::npos);
    CHECK(modal.find("API key") != std::string::npos);
    CHECK(modal.find("id=\"pv-model\"") != std::string::npos);
    // A template is a dropdown now, and the wire format is not asked at all.
    CHECK(modal.find("id=\"pv-template\"") != std::string::npos);
    CHECK(modal.find("It speaks") == std::string::npos);
    CHECK(modal.find("class=\"chip") == std::string::npos);
}

TEST(hardware_has_no_output_card_choice_and_tools_no_edit_checkbox) {
    CHECK(page().eval("(state.settingsPage = 'hardware', views.settings())")
              .find("holds the output") == std::string::npos);
    CHECK(page().eval("(state.settingsPage = 'tools', views.settings())")
              .find("Apply edits without asking") == std::string::npos);
    // And the box has its Auto button on every pane.
    for (const char* pane : {"chat", "code", "source", "preview"}) {
        CHECK(page().eval(std::string("(state.chatPane = '") + pane + "', views.chat())")
                  .find("data-act=\"auto-edits\"") != std::string::npos);
    }
    page().eval("state.chatPane = 'chat'");
}

TEST(the_box_draws_what_is_attached_as_tiles_under_a_plus_and_its_menu) {
    const char* const with_tiles =
        "(function () { state.attached.chat = ["
        "  { path: '/p/Resume.docx', name: 'Resume.docx', kind: 'document', label: 'DOCX', bytes: 5000 },"
        "  { path: '/p/sky.png', name: 'sky.png', kind: 'image', label: 'PNG',"
        "    thumb: 'data:image/jpeg;base64,AAAA', image: { mime: 'image/png', data: 'AAAA' } },"
        "  { path: '/p/r.pdf', name: 'r.pdf', kind: 'document', label: 'PDF', preview: 'Summary <b>x</b>' },"
        "  { path: '/p/src', name: 'src', kind: 'folder', label: 'FOLDER', files: 12 },"
        "  { path: '/p/x.bin', name: 'x.bin', kind: 'file', label: 'BIN', error: 'not text' },"
        "  { path: '/p/late.md', name: 'late.md', kind: 'file', label: 'MD', loading: true }];"
        " state.menu = 'attach:chat';"
        " return views.chat(); })()";
    CHECK_EQ(drawn(with_tiles), "ok");
    const std::string chat = page().eval(with_tiles);
    // The plus, open, with its two items.
    CHECK(chat.find("data-act=\"attach-menu\"") != std::string::npos);
    CHECK(chat.find("aria-expanded=\"true\"") != std::string::npos);
    CHECK(chat.find("Add files or photos") != std::string::npos);
    CHECK(chat.find("Ctrl+U") != std::string::npos);
    CHECK(chat.find("Add folder") != std::string::npos);
    // A tile of each kind, each with a way to take it out again.
    CHECK(chat.find(">DOCX<") != std::string::npos);
    CHECK(chat.find("class=\"tile picture") != std::string::npos);
    CHECK(chat.find("<img src=\"data:image/jpeg;base64,AAAA\"") != std::string::npos);
    CHECK(chat.find("class=\"page-text\">Summary &lt;b&gt;x&lt;/b&gt;") != std::string::npos);
    CHECK(chat.find("12 files") != std::string::npos);
    CHECK(chat.find("tile doc wrong") != std::string::npos);
    CHECK(chat.find("reading...") != std::string::npos);
    std::size_t removable = 0;
    for (std::size_t at = chat.find("data-act=\"attach-remove\""); at != std::string::npos;
         at = chat.find("data-act=\"attach-remove\"", at + 1)) {
        ++removable;
    }
    CHECK_EQ(removable, std::size_t{6});

    // Nothing is sent while one is still being read; then each goes as its
    // path, and the picture with the bytes the window shrank it to.
    CHECK_EQ(page().eval("String(attachmentsFor('chat'))"), "null");
    CHECK_EQ(page().eval("(state.attached.chat[5].loading = false,"
                         " JSON.stringify(attachmentsFor('chat').slice(0, 2)))"),
             "[{\"path\":\"/p/Resume.docx\"},{\"path\":\"/p/sky.png\",\"image\":{\"mime\":\"image/png\",\"data\":\"AAAA\"}}]");
    page().eval("(state.attached.chat = [], state.menu = null)");

    // One box, and one set of tiles: what is attached shows in it and goes
    // with the next message, whatever that asks for.
    const std::string with_one = page().eval(
        "(function () { state.attached.chat = [{ path: '/p/a.md', name: 'a.md', kind: 'file', label: 'MD' }];"
        " var out = views.chat(); state.attached.chat = []; return out; })()");
    CHECK(with_one.find(">MD<") != std::string::npos);
    CHECK(with_one.find("placeholder=\"Ask anything\"") != std::string::npos);
    CHECK_EQ(page().eval("JSON.stringify(Object.keys(state.attached))"), std::string("[\"chat\"]"));
    CHECK_EQ(page().eval("JSON.stringify(Object.keys(state.drafts))"), std::string("[\"chat\"]"));
}

TEST(a_sent_prompt_shows_what_was_attached) {
    const std::string chat = page().eval(
        "(function () { var t = state.snapshot.turns[0]; t.attachments = ["
        " { path: '/p/a.pdf', name: 'a <b>.pdf', label: 'PDF', kind: 'document' }];"
        " turnCache.clear(); var out = views.chat(); delete t.attachments; turnCache.clear(); return out; })()");
    CHECK(chat.find("class=\"attached\"") != std::string::npos);
    CHECK(chat.find("a &lt;b&gt;.pdf") != std::string::npos);
}

TEST(the_drop_overlay_says_where_a_drop_goes_or_why_it_cannot) {
    // The box takes a drop from whichever view, whatever a turn is doing.
    const char* const on =
        "(function (view, what) { var was = state.view; state.view = view; var out = what();"
        " state.view = was; return out; })";
    CHECK_EQ(page().eval(std::string(on) + "('chat', function () { return dropTarget().mode; })"), "chat");
    const std::string from_history =
        page().eval(std::string(on) + "('history', function () { return dropView(dropTarget()); })");
    CHECK(from_history.find("Drop files or folders here") != std::string::npos);
    CHECK(from_history.find("They go in the box on Chat") != std::string::npos);
    // A dialog is closed first.
    CHECK_EQ(page().eval("(function () { var m = state.modal; state.modal = { kind: 'confirm' };"
                         " var why = dropTarget().why; state.modal = m; return why; })()"),
             "Close the dialog first");
    // With no project open a drop is still taken: what it attaches goes with
    // a prompt, and the prompt goes in the Scratchpad.
    CHECK_EQ(page().eval(std::string(on)
                         + "('chat', function () { var open = state.snapshot.project.open;"
                           " state.snapshot.project.open = false; var mode = dropTarget().mode;"
                           " state.snapshot.project.open = open; return mode; })"),
             "chat");
}

TEST(a_drop_the_window_cannot_place_is_copied_in_pieces_and_attached) {
    // The road WebView2 and WKWebView take, with stand-ins for what they hand
    // the page: a folder with a file, a dependency folder, a hidden file and
    // a picture in it, and a file beside it.
    const std::string started = page().eval(R"JS(
      (function () {
        window.__calls = [];
        window.__keptCall = call; window.__keptRender = render;
        render = function () {};
        if (typeof btoa === 'undefined') {
          window.btoa = function (text) {
            var a = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/', out = '';
            for (var i = 0; i < text.length; i += 3) {
              var n = (text.charCodeAt(i) << 16) | ((text.charCodeAt(i + 1) || 0) << 8) | (text.charCodeAt(i + 2) || 0);
              out += a[(n >> 18) & 63] + a[(n >> 12) & 63]
                   + (i + 1 < text.length ? a[(n >> 6) & 63] : '=') + (i + 2 < text.length ? a[n & 63] : '=');
            }
            return out;
          };
        }
        call = function (method, params) {
          window.__calls.push([method, params]);
          if (method === 'attach.store') {
            return Promise.resolve({ path: '/kept/' + params.path, top: '/kept/' + params.path.split('/')[0] });
          }
          if (method === 'attach.inspect') {
            return Promise.resolve({ items: params.paths.map(function (p) {
              return { path: p, name: p.split('/').pop(), kind: p === '/kept/proj' ? 'folder' : 'text', label: 'X' };
            }) });
          }
          return Promise.resolve({});
        };
        function file(name, text) {
          var bytes = Array.from(text).map(function (c) { return c.charCodeAt(0); });
          return { isFile: true, isDirectory: false, name: name, file: function (ok) { ok({
            size: bytes.length,
            slice: function (a, b) { return { arrayBuffer: function () {
              return Promise.resolve(new Uint8Array(bytes.slice(a, b)).buffer); } }; } }); } };
        }
        function folder(name, children) {
          return { isFile: false, isDirectory: true, name: name, createReader: function () {
            var given = false;
            return { readEntries: function (ok) { var out = given ? [] : children; given = true; ok(out); } };
          } };
        }
        state.attached.chat = [];
        window.__done = false;
        keepDropped('chat', [
          folder('proj', [file('b.md', 'hello'), folder('node_modules', [file('x.js', 'no')]),
                          file('.env', 'secret'), file('logo.png', 'png'), file('a.txt', '')]),
          file('notes.txt', 'hi')
        ]).then(function () { window.__done = true; }, function (e) { window.__done = 'failed: ' + e; });
        return 'started';
      })())JS");
    CHECK_EQ(started, "started");
    CHECK_EQ(page().eval("String(window.__done)"), "true");
    // The folder is made first, then what is in it in name order -- without
    // node_modules, the hidden file or the picture -- and then the file.
    CHECK_EQ(page().eval(R"JS(JSON.stringify(window.__calls.filter(function (c) { return c[0] === 'attach.store'; })
                           .map(function (c) { return [c[1].path, c[1].data, !!c[1].folder, !!c[1].append]; })))JS"),
             R"([["proj","",true,false],["proj/a.txt","",false,false],["proj/b.md","aGVsbG8=",false,false],["notes.txt","aGk=",false,false]])");
    // Every piece of one drop goes to the same place.
    CHECK_EQ(page().eval("String(new Set(window.__calls.filter(function (c) { return c[0] === 'attach.store'; })"
                         ".map(function (c) { return c[1].batch; })).size)"),
             "1");
    // And what is attached is the copies, looked at like anything else.
    CHECK_EQ(page().eval("JSON.stringify(state.attached.chat.map(function (t) { return [t.path, t.kind, !!t.loading]; }))"),
             R"([["/kept/proj","folder",false],["/kept/notes.txt","text",false]])");
    page().eval("(call = window.__keptCall, render = window.__keptRender, state.attached.chat = [])");
}

TEST(a_picture_pasted_into_the_box_is_attached_and_text_is_left_to_paste) {
    // What a webview hands the box on Ctrl+V: files, text, or both. A paste
    // that carries files is the box's to attach; one that is text is the
    // box's to paste, which is what it does when nothing stops it.
    const std::string set = page().eval(R"JS(
      (function () {
        window.__calls = [];
        window.__keptCall = call; window.__keptRender = render;
        window.__keptView = state.view;
        render = function () {};
        state.view = 'chat'; state.modal = null; state.error = '';
        if (typeof btoa === 'undefined') {
          window.btoa = function (text) {
            var a = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/', out = '';
            for (var i = 0; i < text.length; i += 3) {
              var n = (text.charCodeAt(i) << 16) | ((text.charCodeAt(i + 1) || 0) << 8) | (text.charCodeAt(i + 2) || 0);
              out += a[(n >> 18) & 63] + a[(n >> 12) & 63]
                   + (i + 1 < text.length ? a[(n >> 6) & 63] : '=') + (i + 2 < text.length ? a[n & 63] : '=');
            }
            return out;
          };
        }
        call = function (method, params) {
          window.__calls.push([method, params]);
          if (method === 'attach.store') return Promise.resolve({ path: '/kept/' + params.path });
          if (method === 'attach.inspect') {
            return Promise.resolve({ items: params.paths.map(function (p) {
              return { path: p, name: p.split('/').pop(), kind: /\.pdf$/.test(p) ? 'document' : 'image', label: 'X' };
            }) });
          }
          if (method === 'attach.image') return Promise.reject(new Error('no canvas here'));
          return Promise.resolve({});
        };
        window.__file = function (name, type, text) {
          var bytes = Array.from(text).map(function (c) { return c.charCodeAt(0); });
          return { name: name, type: type, size: bytes.length,
                   slice: function (a, b) { return { arrayBuffer: function () {
                     return Promise.resolve(new Uint8Array(bytes.slice(a, b)).buffer); } }; } };
        };
        // Ctrl+V into the box, with `files` and `text` on the clipboard.
        // Says whether the paste was taken from the box. Each file comes
        // as WebKitGTK hands a pasted picture over: as an entry too, whose
        // path is not there.
        window.__paste = function (files, text) {
          var taken = false;
          var box = { disabled: false };
          actions['composer-paste'](box, {
            target: box,
            clipboardData: {
              items: files.map(function (f) { return { kind: 'file', type: f.type,
                getAsFile: function () { return f; },
                webkitGetAsEntry: function () { return { isFile: true, isDirectory: false, name: f.name,
                  file: function (ok, fail) { fail(new Error('Path does not exist')); } }; } }; }),
              files: files,
              getData: function (type) { return type === 'text/plain' ? text || '' : ''; } },
            preventDefault: function () { taken = true; } });
          return taken;
        };
        state.attached.chat = [];
        return 'set';
      })())JS");
    CHECK_EQ(set, "set");

    // A screenshot: attached, by the road a drop takes on Windows and macOS.
    CHECK_EQ(page().eval("String(__paste([__file('image.png', 'image/png', 'png')], ''))"), "true");
    CHECK_EQ(page().eval("JSON.stringify(window.__calls.filter(function (c) { return c[0] === 'attach.store'; })"
                         ".map(function (c) { return [c[1].path, c[1].data]; }))"),
             R"([["image.png","cG5n"]])");
    CHECK_EQ(page().eval("JSON.stringify(state.attached.chat.map(function (t) { return [t.path, t.kind]; }))"),
             R"([["/kept/image.png","image"]])");

    // Text is the box's to paste.
    CHECK_EQ(page().eval("String(__paste([], 'some words'))"), "false");
    // So is a table copied with a picture of itself.
    CHECK_EQ(page().eval("String(__paste([__file('image.png', 'image/png', 'png')], 'Q1\\t120\\nQ2\\t95'))"), "false");
    CHECK_EQ(page().eval("String(state.attached.chat.length)"), "1");

    // Files copied in a file manager, with their names as the text; and a
    // picture with no name, which is named for what it is.
    CHECK_EQ(page().eval("String(__paste([__file('photo.jpg', 'image/jpeg', 'jpg')], 'photo.jpg'))"), "true");
    CHECK_EQ(page().eval("String(__paste([__file('report.pdf', 'application/pdf', '%PDF')], 'report.pdf'))"), "true");
    CHECK_EQ(page().eval("String(__paste([__file('', 'image/png', 'png')], ''))"), "true");
    CHECK_EQ(page().eval("JSON.stringify(state.attached.chat.map(function (t) { return t.path; }))"),
             R"(["/kept/image.png","/kept/photo.jpg","/kept/report.pdf","/kept/pasted.png"])");

    // Where a drop would be refused, so is a paste, and it says why.
    CHECK_EQ(page().eval("(state.modal = { kind: 'confirm' }, String(__paste([__file('a.png', 'image/png', 'a')], '')))"),
             "true");
    CHECK_EQ(page().eval("state.error"), "Close the dialog first");
    CHECK_EQ(page().eval("String(state.attached.chat.length)"), "4");

    page().eval("(call = window.__keptCall, render = window.__keptRender, state.view = window.__keptView,"
                " state.modal = null, state.error = '',"
                " state.attached.chat = [])");
}

TEST(files_copied_in_a_file_manager_paste_as_the_files_where_the_window_says_which) {
    // WebKitGTK pastes what a file manager copied as the paths, as text, or
    // as nothing, and hands the page no file. The window reads the clipboard
    // there and says which files are on it; a paste of those attaches the
    // files themselves, as a drop the window places does, and nothing is
    // copied. Anything else pastes as it did.
    const std::string set = page().eval(R"JS(
      (function () {
        window.__calls = [];
        window.__keptCall = call; window.__keptRender = render;
        window.__keptView = state.view;
        render = function () {};
        state.view = 'chat'; state.modal = null; state.error = '';
        call = function (method, params) {
          window.__calls.push([method, params]);
          if (method === 'attach.inspect') {
            return Promise.resolve({ items: params.paths.map(function (p) {
              return { path: p, name: p.split('/').pop(), kind: 'text', label: 'TXT' }; }) });
          }
          return Promise.resolve({ path: '/kept/copy' });
        };
        // Ctrl+V into the box with `text` on the clipboard and no file handed
        // over. Says whether the box took the paste.
        window.__pasteText = function (text) {
          var taken = false;
          var box = { disabled: false };
          actions['composer-paste'](box, {
            target: box,
            clipboardData: { items: [], files: [],
                             getData: function (type) { return type === 'text/plain' ? text : ''; } },
            preventDefault: function () { taken = true; } });
          return taken;
        };
        state.attached.chat = [];
        return 'set';
      })())JS");
    CHECK_EQ(set, "set");
    const auto paths = [] {
        return page().eval("JSON.stringify(state.attached.chat.map(function (t) { return t.path; }))");
    };

    // Nothing said, as on Windows and macOS: paths pasted are text.
    CHECK_EQ(page().eval("String(__pasteText('/home/me/a b.txt'))"), "false");

    // GNOME Files and Nemo: the paths come as the text. The files are
    // attached where they are.
    page().eval("window.crucibleCopied(['/home/me/a b.txt', '/home/me/pics', 7])");
    CHECK_EQ(page().eval("String(__pasteText('/home/me/a b.txt\\n/home/me/pics'))"), "true");
    CHECK_EQ(paths(), R"(["/home/me/a b.txt","/home/me/pics"])");
    CHECK_EQ(page().eval("JSON.stringify(window.__calls.filter(function (c) { return c[0] === 'attach.inspect'; })"
                         ".map(function (c) { return c[1].paths; }))"),
             R"([["/home/me/a b.txt","/home/me/pics"]])");
    CHECK_EQ(page().eval("String(window.__calls.filter(function (c) { return c[0] === 'attach.store'; }).length)"),
             "0");

    // Dolphin: no text at all, or the URIs.
    page().eval("state.attached.chat = []");
    CHECK_EQ(page().eval("String(__pasteText(''))"), "true");
    CHECK_EQ(paths(), R"(["/home/me/a b.txt","/home/me/pics"])");
    page().eval("state.attached.chat = []");
    CHECK_EQ(page().eval("String(__pasteText('file:///home/me/a%20b.txt\\nfile:///home/me/pics'))"), "true");
    CHECK_EQ(paths(), R"(["/home/me/a b.txt","/home/me/pics"])");

    // Text that names none of them was copied after them.
    page().eval("state.attached.chat = []");
    CHECK_EQ(page().eval("String(__pasteText('a note to self'))"), "false");

    // The middle button pastes the selection, whatever the clipboard holds:
    // WebKitGTK hands the page the clipboard's paths with it all the same.
    CHECK_EQ(page().eval("(middleButton({ button: 1 }), String(__pasteText('/home/me/a b.txt')))"), "false");
    CHECK_EQ(page().eval("String(state.attached.chat.length)"), "0");
    page().eval("middleAt = 0");
    CHECK_EQ(page().eval("(middleButton({ button: 0 }), String(__pasteText('/home/me/a b.txt')))"), "true");
    CHECK_EQ(paths(), R"(["/home/me/a b.txt","/home/me/pics"])");

    // Where a drop would be refused, so is this paste, and it says why.
    page().eval("state.attached.chat = []");
    CHECK_EQ(page().eval("(state.modal = { kind: 'confirm' }, String(__pasteText('/home/me/pics')))"), "true");
    CHECK_EQ(page().eval("state.error"), "Close the dialog first");
    CHECK_EQ(page().eval("String(state.attached.chat.length)"), "0");
    page().eval("state.modal = null; state.error = ''");

    // Something else copied over them: paths are text again.
    page().eval("window.crucibleCopied([])");
    CHECK_EQ(page().eval("String(__pasteText('/home/me/a b.txt'))"), "false");

    page().eval("(call = window.__keptCall, render = window.__keptRender, state.view = window.__keptView,"
                " state.modal = null, state.error = '',"
                " state.attached.chat = [])");
}

TEST(the_empty_chat_suggests_what_fits_where_it_is) {
    const char* const empty =
        "(function (project) { var was = state.snapshot.project,"
        " runtimes = state.runtimes, turns = state.snapshot.turns;"
        " state.snapshot.project = project; state.snapshot.turns = [];"
        " state.runtimes = { loadable: true, runtimes: [{ installed: true }] };"
        " var out = views.chat();"
        " state.snapshot.project = was; state.runtimes = runtimes;"
        " state.snapshot.turns = turns; return out; })";
    // A project open: something to ask about it.
    const std::string project =
        page().eval(std::string(empty) + "({ open: true, root: '/home/me/orbit', name: 'orbit' })");
    CHECK(project.find("What is in this project?") != std::string::npos);
    // No project, or a chat's own scratch folder: nothing about files that
    // are not there.
    for (const char* none : {"{ open: false }",
                             "{ open: true, root: '/home/me/.crucible/Scratchpad/1', scratchpad: true }"}) {
        const std::string chat = page().eval(std::string(empty) + "(" + none + ")");
        CHECK(chat.find("Ask anything") != std::string::npos);
        CHECK(chat.find("Explain something to me") != std::string::npos);
        CHECK(chat.find("this project") == std::string::npos);
        CHECK(chat.find("failing test") == std::string::npos);
    }
}

TEST(an_allowed_write_stays_drawn_the_way_it_was_offered) {
    // A new file: the code itself, colored, numbered, on the green of an
    // addition -- not a gray unified diff with a header and a + on each line.
    const std::string created = page().eval(
        "writtenBlock('@@ line 1 @@\\n+def greet(name):\\n+    return name\\n', 'src/hello.py')");
    CHECK(created.find("code-add") != std::string::npos);
    CHECK(created.find(">python<") != std::string::npos);
    CHECK(created.find("@@") == std::string::npos);
    CHECK(created.find("class=\"kw\"") != std::string::npos || created.find("<span") != std::string::npos);

    // An edit: the lines that moved, matched up again, so the line between
    // two changes that neither touched reads as left alone.
    const std::string changed = page().eval(
        "writtenBlock('@@ line 1 @@\\n-def greet(name):\\n-\\n-if main:\\n-    print(1)\\n"
        "+def greet(name, n):\\n+\\n+if main:\\n+    print(2)\\n', 'hello.py')");
    CHECK(changed.find("from line 1") != std::string::npos);
    CHECK(changed.find("+2  \xE2\x88\x92" "2") != std::string::npos);
    CHECK(changed.find("dl dl-same") != std::string::npos);

    // In a turn: a write's action draws this, anything else its output.
    CHECK(page().eval("actionBody({ summary: 'created a.py', body: '@@ line 1 @@\\n+x = 1\\n', language: 'a.py' })")
              .find("code-add") != std::string::npos);
    CHECK(page().eval("actionBody({ summary: 'ran ls', body: 'a.py\\nb.py', language: '' })")
              .find("code-add") == std::string::npos);
}

TEST(the_line_beside_an_expert_says_how_it_was_routed_only_when_unusual) {
    CHECK(page().eval("views.chat()").find("router model") == std::string::npos);
    // How sure the delegator was, and a prompt sent to one expert, are said
    // when the line is hovered, not on it: beside the name is the room the
    // live readout takes while a reply arrives.
    const std::string chosen =
        page().eval("turnWho({ route: { expert: 'physics', confidence: 0.93, source: 'router model' }, load_ms: 2300 })");
    CHECK(chosen.find(">93%<") == std::string::npos);
    CHECK(chosen.find("title=\"Chosen by the delegator, 93% sure\"") != std::string::npos);
    CHECK(chosen.find(">swapped in 2.3s<") != std::string::npos);
    // A turn that failed took its time as well, and what it waited for most
    // often did not come in.
    CHECK(page().eval("turnWho({ route: { expert: 'physics', source: 'pinned' }, load_ms: 2300, failed: true })")
              .find("swapped in") == std::string::npos);
    const std::string pinned = page().eval("turnWho({ route: { expert: 'physics', confidence: 1, source: 'pinned' } })");
    CHECK(pinned.find(">pinned<") == std::string::npos);
    CHECK(pinned.find("100%") == std::string::npos);
    CHECK(pinned.find("title=\"Sent to this expert\"") != std::string::npos);
    // When the delegator could not route it, the line still says so.
    CHECK(page().eval("turnWho({ route: { expert: 'physics', confidence: 0.4, source: 'fallback' } })")
              .find(">fallback<") != std::string::npos);
    CHECK(page().eval("turnWho({ route: { expert: 'physics', confidence: 0.8, source: 'keywords' } })")
              .find(">keywords<") != std::string::npos);
}

TEST(with_no_project_the_box_is_open_and_nothing_is_said_about_it) {
    const std::string chat = page().eval(
        "(function () { var project = state.snapshot.project,"
        " runtimes = state.runtimes, turns = state.snapshot.turns;"
        " state.snapshot.project = { open: false }; state.snapshot.turns = [];"
        " state.runtimes = { loadable: true, runtimes: [{ installed: true }] };"
        " var out = views.chat();"
        " state.snapshot.project = project; state.runtimes = runtimes;"
        " state.snapshot.turns = turns; return out; })()");
    CHECK(chat.find("Ask anything") != std::string::npos);
    CHECK(chat.find("This chat gets a scratch folder") == std::string::npos);
    CHECK(chat.find("placeholder=\"Ask anything\"") != std::string::npos);
    CHECK(chat.find("id=\"prompt\" data-draft data-sized data-key=\"composer-key\" data-input=\"composer-grow\"") != std::string::npos);
    CHECK(chat.find("open a project to start") == std::string::npos);
    // Somewhere to start, a small app among it: the box makes software as
    // well as answers questions.
    CHECK(chat.find(">Build a small web app<") != std::string::npos);
    // No folder yet, so nothing beside the conversation either.
    CHECK(chat.find("class=\"pane-nav\"") == std::string::npos);
}

TEST(the_side_menu_lists_recent_chats_across_projects_and_the_projects) {
    const std::string side = page().eval(
        "(function () { var r = state.recents, session = state.snapshot.session;"
        " state.snapshot.session = '20261005-101500';"
        " state.recents = { chats: ["
        "   { id: '20261005-101500', title: 'why <b>orbits</b> decay', when: '1 hour ago', turns: 3,"
        "     project: '/home/me/orbit', project_name: 'orbit' },"
        "   { id: '20261004-090000', title: 'draft a note', when: 'yesterday', turns: 1,"
        "     project: '/home/me/.crucible/Scratchpad', project_name: 'Scratchpad' }],"
        "   projects: [{ root: '/home/me/orbit', name: 'orbit', display: '~/orbit', current: true },"
        "              { root: '/home/me/.crucible/Scratchpad', name: 'Scratchpad', display: '~/.crucible/Scratchpad' }] };"
        " var out = recentsView();"
        " state.recents = r; state.snapshot.session = session; return out; })()");
    CHECK(side.find(">CHATS<") != std::string::npos);
    CHECK(side.find("New chat") != std::string::npos);
    CHECK(side.find("Open project") != std::string::npos);
    CHECK(side.find("class=\"action small\" data-act=\"new-chat\"") != std::string::npos);
    CHECK(side.find("why &lt;b&gt;orbits&lt;/b&gt; decay") != std::string::npos);
    CHECK(side.find("data-act=\"recent-chat\" data-id=\"20261004-090000\" data-project=\"/home/me/.crucible/Scratchpad\"") != std::string::npos);
    CHECK(side.find("class=\"recent here\"") != std::string::npos);
    CHECK(side.find("data-act=\"recent-project\" data-path=\"/home/me/orbit\"") != std::string::npos);
    // History is here, under the chats, and no longer in the top bar.
    CHECK(side.find("data-act=\"view\" data-view=\"history\"") != std::string::npos);
    CHECK(page().eval("topView()").find("data-view=\"history\"") == std::string::npos);
    // All of it in the side menu, the models at its foot.
    const std::string menu = page().eval("sideView()");
    const std::size_t chats = menu.find(">CHATS<");
    const std::size_t projects = menu.find(">PROJECTS<");
    const std::size_t local = menu.find(">LOCAL<");
    const std::size_t frontier = menu.find(">FRONTIER<");
    CHECK(chats != std::string::npos && projects != std::string::npos
          && local != std::string::npos && frontier != std::string::npos);
    CHECK(chats < projects && projects < local && local < frontier);
    // And nothing of it on the other side of the conversation.
    CHECK(page().eval("views.chat().split('class=\"pane chat-pane\"')[1]").find(">CHATS<") == std::string::npos);
    // Folded, nothing of it is left.
    CHECK_EQ(page().eval("(function () { var w = state.sidebar; state.sidebar = 0; var out = sideView();"
                         " state.sidebar = w; return out; })()"), std::string());
}

TEST(each_recent_chat_and_project_has_a_bin_but_not_while_something_runs) {
    const char* const draw =
        "(function (busy) { var r = state.recents, b = state.snapshot.busy;"
        " state.snapshot.busy = busy;"
        " state.recents = { chats: ["
        "   { id: '20261005-101500', title: 'orbits', when: '1 hour ago', turns: 3,"
        "     project: '/home/me/orbit', project_name: 'orbit' },"
        "   { id: '20261004-090000', title: 'a note', when: 'yesterday', turns: 1, scratch: true,"
        "     project: '/home/me/.crucible/Scratchpad/20261004-090000', project_name: 'Scratchpad' }],"
        "   projects: [{ root: '/home/me/orbit', name: 'orbit', display: '~/orbit' }] };"
        " var out = recentsView();"
        " state.recents = r; state.snapshot.busy = b; return out; })";
    const std::string idle = page().eval(std::string(draw) + "(false)");
    CHECK(idle.find("data-act=\"chat-delete\" data-id=\"20261005-101500\"") != std::string::npos);
    CHECK(idle.find("data-scratch=\"1\"") != std::string::npos);    // its folder goes too
    CHECK(idle.find("data-act=\"project-forget\" data-path=\"/home/me/orbit\"") != std::string::npos);
    CHECK(idle.find("class=\"r-row\"") != std::string::npos);
    const std::string busy = page().eval(std::string(draw) + "(true)");
    CHECK(busy.find("r-trash") == std::string::npos);
    CHECK(busy.find("data-act=\"recent-chat\"") != std::string::npos);
}

TEST(the_side_menu_ends_with_the_models_at_work) {
    // Local models above, the frontier model in use below: what each holds,
    // what it has cost, and how much of its provider's limits is used.
    const char* const draw =
        "(function (snap) { var was = {}; for (var k in snap) { was[k] = state.snapshot[k]; state.snapshot[k] = snap[k]; }"
        " var out = sideView();"
        " for (var k2 in snap) state.snapshot[k2] = was[k2]; return out; })";
    const std::string busy = std::string(draw) + "({"
        " memory_total: 25769803776,"
        " local_models: [{ seat: '', file: 'router.gguf', bytes: 1073741824, delegator: true },"
        "                { seat: 'math', file: 'math.gguf', bytes: 9663676416, delegator: false }],"
        " frontier: [{ provider: 'Anthropic', model: 'claude-opus-5-5', last: 2, prompt: 50000, context: 200000,"
        "   session: { input: 1000, cache_read: 40000, cache_write: 0, output: 900, requests: 3, cost: 0.4213 },"
        "   month: { input: 9000, cache_read: 90000, cache_write: 0, output: 9000, requests: 30, cost: 12.3 },"
        "   limits: [{ what: 'requests', limit: 50, remaining: 4, resets: '6m0s' }] },"
        "  { provider: 'OpenAI', model: 'gpt-5', last: 1, prompt: 0, context: 0,"
        "   session: { input: 10, cache_read: 0, cache_write: 0, output: 5, requests: 1 },"
        "   month: { input: 10, cache_read: 0, cache_write: 0, output: 5, requests: 1 }, limits: [] }] })";
    CHECK_EQ(drawn(busy), "ok");
    const std::string panel = page().eval(busy);
    const std::size_t local = panel.find(">LOCAL<");
    const std::size_t frontier = panel.find(">FRONTIER<");
    CHECK(local != std::string::npos);
    CHECK(frontier != std::string::npos);
    CHECK(local < frontier);
    // Each by the model's name, and whose it is on hover.
    CHECK(panel.find(">router<") != std::string::npos);
    CHECK(panel.find(">math<") != std::string::npos);
    CHECK(panel.find("Delegator: router.gguf") != std::string::npos);
    CHECK(panel.find("Mathematics: math.gguf") != std::string::npos);
    CHECK(panel.find("9.0 GB") != std::string::npos);
    CHECK(panel.find("claude-opus-5-5") != std::string::npos);
    CHECK(panel.find("$0.42") != std::string::npos);
    CHECK(panel.find("this month") != std::string::npos);
    CHECK(panel.find("$12") != std::string::npos);
    CHECK(panel.find("4 of 50 left") != std::string::npos);
    CHECK(panel.find("u-meter full") != std::string::npos);    // 46 of 50 used
    CHECK(panel.find("25%") != std::string::npos);             // the context
    CHECK(panel.find("gpt-5") != std::string::npos);
    CHECK(panel.find("15 tokens") != std::string::npos);       // no price for it

    // Nothing loaded and nothing asked: it says so, and offers a provider.
    const std::string empty = std::string(draw) + "({ local_models: [], frontier: [], experts: [] })";
    CHECK_EQ(drawn(empty), "ok");
    const std::string none = page().eval(empty);
    CHECK(none.find("None loaded") != std::string::npos);
    CHECK(none.find("data-page=\"providers\"") != std::string::npos);
}

TEST(a_turns_thinking_starts_shut_and_stays_the_way_it_was_left) {
    const char* const thought =
        "(function () { var t = turnsView(state.snapshot.turns, 0);"
        " return t.slice(t.indexOf('<details class=\"work thought\"'), t.indexOf('<summary title=\"Thinking\"')); })()";
    CHECK(page().eval(thought).find(" open") == std::string::npos);
    page().eval("thoughtsOpen.add(thoughtKey(0))");
    CHECK(page().eval(thought).find(" open") != std::string::npos);
    page().eval("thoughtsOpen.clear()");
    // And there is no setting for it any more.
    CHECK(page().eval("(function () { state.settingsPage = 'generation'; return views.settings(); })()")
              .find("show_reasoning") == std::string::npos);
}

TEST(general_settings_start_with_the_models_folder) {
    const std::string drawn =
        page().eval("(function () { state.settingsPage = 'general'; return views.settings(); })()");
    const std::string general = drawn.substr(drawn.find("class=\"settings-page\""));
    CHECK(general.find("<h2>MODELS</h2>") != std::string::npos);
    CHECK(general.find("<h2>MODELS</h2>") < general.find("DELEGATOR</h2>"));
}

TEST(an_mlx_model_is_offered_to_an_expert_and_to_the_delegator_where_mlx_runs) {
    const char* const with_models =
        "(function (what) { var m = state.models; state.models = { directory: '/m', display: '/m',"
        "  models: [{ name: 'small.gguf', bytes: 1000, format: 'gguf' },"
        "           { name: 'mlx-community/Qwen3-4B-4bit', bytes: 2000, format: 'mlx' }] %s };"
        "  var out = what(); state.models = m; return out; })";
    const auto with = [&](const std::string& extra, const std::string& expression) {
        char buffer[512];
        std::snprintf(buffer, sizeof(buffer), with_models, extra.c_str());
        return page().eval(std::string(buffer) + "(function () { return " + expression + "; })");
    };
    const std::string expert = with("", "modelSelect('', '', {})");
    CHECK(expert.find("mlx-community/Qwen3-4B-4bit (MLX, ") != std::string::npos);
    CHECK(expert.find("cannot run here") == std::string::npos);
    // The delegator's menu too, since an MLX model routes in a helper of its
    // own (src/llm/mlx_delegator.hpp).
    const std::string delegator = with("", "modelSelect('', '', {}, true)");
    CHECK(delegator.find("value=\"mlx-community/Qwen3-4B-4bit\" disabled") == std::string::npos);
    CHECK(delegator.find("Qwen3-4B-4bit (MLX, 2.0 KB)") != std::string::npos);
    CHECK(delegator.find("cannot") == std::string::npos);
    CHECK(delegator.find("value=\"small.gguf\" disabled") == std::string::npos);
    CHECK(delegator.find("small.gguf") != std::string::npos);
    // Where MLX cannot run, it is listed -- so it is plain it was found --
    // and not offered, with the reason on it.
    const std::string here = with(", cannot: { mlx: 'MLX does not run on Windows' }", "modelSelect('', '', {})");
    CHECK(here.find("cannot run here") != std::string::npos);
    CHECK(here.find(" disabled") != std::string::npos);
    CHECK(here.find("MLX does not run on Windows") != std::string::npos);
    // And not to the delegator either, there.
    const std::string routing_here =
        with(", cannot: { mlx: 'MLX does not run on Windows' }", "modelSelect('', '', {}, true)");
    CHECK(routing_here.find("value=\"mlx-community/Qwen3-4B-4bit\" disabled") != std::string::npos);
    CHECK(routing_here.find("cannot run here") != std::string::npos);
}

TEST(a_model_no_runtime_here_reads_says_so_and_an_expert_can_have_a_runtime_of_its_own) {
    const auto drawn = [](const std::string& runtimes, const std::string& cannot, const std::string& seat,
                          const std::string& chosen) {
        return page().eval(R"JS((() => {
            const was = [state.models, state.config, state.settingsPage, state.snapshot.experts, state.runners];
            state.runners = null;
            state.models = { directory: '/m', display: '/m', cannot: )JS" + cannot + R"JS(, runtimes: )JS" + runtimes + R"JS(,
              models: [{ name: 'small.gguf', path: '/m/small.gguf', bytes: 1000, format: 'gguf' },
                       { name: 'Qwen/Qwen3-4B', path: '/m/Qwen/Qwen3-4B', bytes: 2000, format: 'safetensors' },
                       { name: 'Qwen/Qwen3-4B-AWQ', path: '/m/Qwen/Qwen3-4B-AWQ', bytes: 1000, format: 'safetensors',
                         refused: ['transformers'] },
                       { name: 'Qwen/Qwen3-4B-GPTQ', path: '/m/Qwen/Qwen3-4B-GPTQ', bytes: 1000, format: 'safetensors',
                         refused: ['transformers'], cannot: 'Needs vLLM' }] };
            state.snapshot.experts = [{ id: 'math', name: 'Math', tag: 'MATH', blurb: '', phase: 'idle' }];
            state.config = { ...state.config, runtimes: )JS" + chosen + R"JS(, experts: [{ id: 'math', name: 'Math', )JS" + seat + R"JS( }] };
            state.settingsPage = 'experts';
            const out = views.settings();
            [state.models, state.config, state.settingsPage, state.snapshot.experts, state.runners] = was;
            return out; })())JS");
    };
    const std::string llama = "{ id: 'llama.cpp', name: 'llama.cpp', formats: ['gguf'] }";
    const std::string small = "{ id: 'smallm', name: 'SmaLLM', formats: ['gguf'] }";

    // Listed, so that it is plain it was found, with what is missing on it.
    const std::string alone = drawn("[" + llama + "]", "{ safetensors: 'Needs a runtime for Safetensors' }",
                                    "model: 'small.gguf'", "{}");
    CHECK(alone.find("Qwen/Qwen3-4B (Safetensors, 2.0 KB), needs a runtime") != std::string::npos);
    CHECK(alone.find("value=\"Qwen/Qwen3-4B\" disabled title=\"Needs a runtime for Safetensors\"") != std::string::npos);
    // With one runtime for GGUFs there is nothing to choose.
    CHECK(alone.find("expert-runtime") == std::string::npos);

    const std::string both = drawn("[" + llama + ", " + small + "]", "{}", "model: 'small.gguf'", "{}");
    CHECK(both.find("data-change=\"expert-runtime\" data-id=\"math\"") != std::string::npos);
    CHECK(both.find("<option value=\"\" selected>Default (llama.cpp)</option>") != std::string::npos);
    CHECK(both.find("<option value=\"smallm\">SmaLLM</option>") != std::string::npos);
    // The default is what is chosen for the format, and its own is its own.
    const std::string own = drawn("[" + llama + ", " + small + "]", "{}", "model: 'small.gguf', runtime: 'llama.cpp'",
                                  "{ gguf: 'smallm' }");
    CHECK(own.find("<option value=\"\">Default (SmaLLM)</option>") != std::string::npos);
    CHECK(own.find("<option value=\"llama.cpp\" selected>llama.cpp</option>") != std::string::npos);
    // One it was given and that has been deleted since.
    CHECK(drawn("[" + llama + "]", "{}", "model: 'small.gguf', runtime: 'smallm'", "{}")
              .find("<option value=\"smallm\" selected>smallm (not here)</option>") != std::string::npos);
    // A provider's model runs where the provider runs it.
    CHECK(drawn("[" + llama + ", " + small + "]", "{}", "model: 'small.gguf', provider: 'openai'", "{}")
              .find("expert-runtime") == std::string::npos);

    // One whose weights are rounded off in a way that not every runtime of
    // its format reads: offered by those that do, and by none it says so.
    const std::string plain = "{ id: 'transformers', name: 'Transformers', formats: ['safetensors'] }";
    const std::string fast  = "{ id: 'vllm', name: 'vLLM', formats: ['safetensors'] }";
    const std::string quick = "{ id: 'sglang', name: 'SGLang', formats: ['safetensors'] }";
    const std::string three = drawn("[" + plain + ", " + fast + ", " + quick + "]", "{}", "model: 'Qwen/Qwen3-4B-AWQ'",
                                    "{ safetensors: 'transformers' }");
    CHECK(three.find("<option value=\"\" selected>Default (vLLM)</option>") != std::string::npos);
    CHECK(three.find("<option value=\"sglang\">SGLang</option>") != std::string::npos);
    CHECK(three.find("<option value=\"transformers\">") == std::string::npos);
    CHECK(drawn("[" + plain + "]", "{}", "model: ''", "{}")
              .find("value=\"Qwen/Qwen3-4B-GPTQ\" disabled title=\"Needs vLLM\"") != std::string::npos);
}

TEST(a_seat_on_a_providers_model_shows_it_before_the_providers_are_read) {
    // Settings opens before its read of the providers lands, and a provider
    // can be gone from the list a seat was given from. The seat's menu still
    // shows its model, by whose it is, rather than "(none)".
    const char* const with =
        "(function (providers, names) { var p = state.providers, c = state.config.providers;"
        " state.providers = providers; state.config.providers = names;"
        " var out = modelSelect('claude-opus-5-5', 'anthropic', { 'aria-label': 'Model' });"
        " state.providers = p; state.config.providers = c; return out; })";
    const std::string saved = "[{ id: 'anthropic', name: 'Anthropic', kind: 'anthropic' }]";
    for (const std::string& providers : {std::string("null"), std::string("{ providers: [], known: [] }")}) {
        CHECK_EQ(drawn(std::string(with) + "(" + providers + ", " + saved + ")"), "ok");
        const std::string unread = page().eval(std::string(with) + "(" + providers + ", " + saved + ")");
        CHECK(unread.find("<option value=\"anthropic|claude-opus-5-5\" selected>claude-opus-5-5  (Anthropic)</option>")
              != std::string::npos);
    }
    // A provider the config has no name for is called by its id.
    CHECK(page().eval(std::string(with) + "(null, [])").find(">claude-opus-5-5  (anthropic)</option>")
          != std::string::npos);
    // Listed, it is offered once, under its provider.
    const std::string listed = page().eval(
        std::string(with) + "({ providers: [{ id: 'anthropic', name: 'Anthropic', models: ['claude-opus-5-5'],"
                            " on_your_network: false }], known: [] }, " + saved + ")");
    int offered = 0;
    for (std::size_t at = listed.find("value=\"anthropic|claude-opus-5-5\""); at != std::string::npos;
         at = listed.find("value=\"anthropic|claude-opus-5-5\"", at + 1)) {
        ++offered;
    }
    CHECK_EQ(offered, 1);
    CHECK(listed.find("claude-opus-5-5  (Anthropic)") == std::string::npos);
}

namespace {

/// Settings' General page with the calls it makes kept in window.__calls and
/// answered with nothing much, a folder of `models` and the delegator
/// `chosen`, on a machine with `cards`. Undone by delegator_page_restored.
std::string delegator_page(const std::string& models, const std::string& chosen, const std::string& cards) {
    return page().eval(R"JS(
      (function (models, chosen, cards) {
        window.__calls = [];
        window.__kept = { call: call, render: render, models: state.models, config: state.config,
                          view: state.view, page: state.settingsPage, lastView: state.lastView,
                          devices: state.devices };
        render = function () {};
        call = function (method, params) {
          window.__calls.push([method, params]);
          if (method === 'market.search') return Promise.resolve({ listings: [], next: '' });
          if (method === 'market.model') return Promise.resolve({ id: params.id, format: 'gguf', options: [] });
          if (method === 'market.readme') return Promise.resolve({ text: '' });
          if (method === 'config') return Promise.resolve(state.config);
          return Promise.resolve({});
        };
        state.config = Object.assign({}, state.config || {}, { router: { model: chosen } });
        state.models = { directory: '/m', display: '/m', models: models };
        state.devices = { gpus: cards.map(function (bytes, i) {
                            return { index: i, name: 'card', backend: 'CUDA', memory_total: bytes, memory_free: bytes }; }),
                          support: { split: '', gpu_only: '', vram_only: '' } };
        state.settingsPage = 'general';
        return 'set';
      }))JS" + std::string("(") + models + ", '" + chosen + "', " + cards + ")");
}

void delegator_page_restored() {
    page().eval("(function (k) { call = k.call; render = k.render; state.models = k.models; state.config = k.config;"
                " state.view = k.view; state.settingsPage = k.page; state.lastView = k.lastView;"
                " state.devices = k.devices; delegatorWanted = null;"
                " market().selected = ''; market().detail = null; market().query = ''; market().results = null; })"
                "(window.__kept)");
}

}  // namespace

TEST(a_folder_with_nothing_that_routes_here_gets_the_delegator_one_and_seats_it) {
    // A folder may hold MLX models only. On a Mac that runs them, one of them
    // can be the delegator, and there is nothing to get. Where MLX cannot
    // run, none of them can route, so beside the delegator's menu Get one
    // opens Models on a small GGUF, and once it is in the folder it is the
    // delegator.
    const std::string set = delegator_page(
        "[{ name: 'mlx-community/Qwen3-4B-4bit', path: '/m/mlx-community/Qwen3-4B-4bit', bytes: 2000, format: 'mlx' }]",
        "", "[]");
    CHECK_EQ(set, "set");
    CHECK(page().eval("views.settings()").find("data-act=\"delegator-get\"") == std::string::npos);
    page().eval("state.models.cannot = { mlx: 'MLX does not run on Windows' }");
    const std::string drawn = page().eval("views.settings()");
    CHECK(drawn.find("Qwen3-4B-4bit (MLX, ") != std::string::npos);
    CHECK(drawn.find("data-act=\"delegator-get\"") != std::string::npos);

    page().eval("actions['delegator-get']()");
    CHECK_EQ(page().eval("state.view"), "models");
    CHECK_EQ(page().eval("market().selected"), "LiquidAI/LFM2.5-1.2B-Instruct-GGUF");

    // Nothing is seated before the file is there.
    page().eval("seatWantedDelegator()");
    CHECK_EQ(page().eval("String(window.__calls.filter(function (c) { return c[0] === 'config.set'; }).length)"), "0");

    page().eval("state.models.models.push({ name: 'LiquidAI/LFM2.5-1.2B-Instruct-GGUF/LFM2.5-1.2B-Instruct-Q8_0.gguf',"
                " path: '/m/x.gguf', bytes: 1e9, format: 'gguf' }); seatWantedDelegator()");
    CHECK_EQ(page().eval("JSON.stringify(window.__calls.filter(function (c) { return c[0] === 'config.set'; })"
                         ".map(function (c) { return c[1]; }))"),
             R"([{"router":{"model":"LiquidAI/LFM2.5-1.2B-Instruct-GGUF/LFM2.5-1.2B-Instruct-Q8_0.gguf"}}])");
    // Once: a later draw seats nothing again.
    page().eval("seatWantedDelegator()");
    CHECK_EQ(page().eval("String(window.__calls.filter(function (c) { return c[0] === 'config.set'; }).length)"), "1");

    // With a GGUF in the folder there is nothing to get.
    CHECK(page().eval("views.settings()").find("data-act=\"delegator-get\"") == std::string::npos);

    // A folder Crucible may not read says so, rather than counting none.
    page().eval("state.models = { directory: '/m', display: '/m', models: [], problem: 'Permission denied' }");
    const std::string blocked = page().eval("views.settings()");
    CHECK(blocked.find("<span class=\"bad\">Permission denied</span>") != std::string::npos);
    CHECK(blocked.find("0 models") == std::string::npos);

    // Cards that hold a better delegator get that one instead.
    page().eval("state.models = { directory: '/m', display: '/m', models: [] };"
                " state.devices.gpus = [{ index: 0, name: 'card', backend: 'Metal', memory_total: 11e9, memory_free: 9e9 }];"
                " actions['delegator-get']()");
    CHECK_EQ(page().eval("market().selected"), "unsloth/Qwen3-4B-Instruct-2507-GGUF");
    delegator_page_restored();
}

TEST(a_weaker_delegator_is_offered_a_better_one_the_cards_hold) {
    const char* const lfm = "{ name: 'LiquidAI/LFM2.5-2.6B-GGUF/LFM2.5-2.6B-F16.gguf', path: '/m/l.gguf', bytes: 5e9, format: 'gguf' }";
    const auto offered = [] {
        const std::string drawn = page().eval("views.settings()");
        return drawn.find("Qwen3 4B routes better") != std::string::npos
            && drawn.find("data-act=\"delegator-get\"") != std::string::npos;
    };
    const auto seated = [] {
        return page().eval("JSON.stringify(window.__calls.filter(function (c) { return c[0] === 'config.set'; })"
                           ".map(function (c) { return c[1].router.model; }))");
    };

    // An LFM chosen beside cards of 40 GB: a couple of words and a button,
    // which opens Models on Qwen3 4B and seats it once it is in the folder.
    CHECK_EQ(delegator_page(std::string("[") + lfm + "]", "LiquidAI/LFM2.5-2.6B-GGUF/LFM2.5-2.6B-F16.gguf",
                            "[12e9, 16e9, 12e9]"),
             "set");
    CHECK(offered());
    page().eval("actions['delegator-get']()");
    CHECK_EQ(page().eval("market().selected"), "unsloth/Qwen3-4B-Instruct-2507-GGUF");
    page().eval("seatWantedDelegator()");
    CHECK_EQ(seated(), "[]");
    page().eval("state.models.models.push({ name: 'unsloth/Qwen3-4B-Instruct-2507-GGUF/Qwen3-4B-Instruct-2507-Q4_K_M.gguf',"
                " path: '/m/q.gguf', bytes: 2.5e9, format: 'gguf' }); seatWantedDelegator()");
    CHECK_EQ(seated(), R"(["unsloth/Qwen3-4B-Instruct-2507-GGUF/Qwen3-4B-Instruct-2507-Q4_K_M.gguf"])");
    delegator_page_restored();

    // Fetched in another quantization than the one offered, it is seated all
    // the same.
    CHECK_EQ(delegator_page(std::string("[") + lfm + "]", "LiquidAI/LFM2.5-2.6B-GGUF/LFM2.5-2.6B-F16.gguf",
                            "[12e9, 16e9, 12e9]"),
             "set");
    page().eval("actions['delegator-get']()");
    CHECK_EQ(page().eval("market().selected"), "unsloth/Qwen3-4B-Instruct-2507-GGUF");
    page().eval("state.models.models.push({ name: 'unsloth/Qwen3-4B-Instruct-2507-GGUF/Qwen3-4B-Instruct-2507-Q8_0.gguf',"
                " path: '/m/q8.gguf', bytes: 4.3e9, format: 'gguf' }); seatWantedDelegator()");
    CHECK_EQ(seated(), R"(["unsloth/Qwen3-4B-Instruct-2507-GGUF/Qwen3-4B-Instruct-2507-Q8_0.gguf"])");
    delegator_page_restored();

    // One the folder holds already, from anybody's upload, is seated at once
    // and nothing is fetched. Not an MLX copy beside it, since what the list
    // offers is a GGUF.
    const char* const mlx = "{ name: 'mlx-community/Qwen3-4B-Instruct-2507-4bit', path: '/m/mlx', bytes: 2.3e9, format: 'mlx' }";
    const char* const bartowski = "{ name: 'bartowski/Qwen_Qwen3-4B-Instruct-2507-GGUF/Qwen_Qwen3-4B-Instruct-2507-Q4_K_M.gguf',"
                                  " path: '/m/b.gguf', bytes: 2.5e9, format: 'gguf' }";
    CHECK_EQ(delegator_page(std::string("[") + lfm + ", " + mlx + ", " + bartowski + "]",
                            "LiquidAI/LFM2.5-2.6B-GGUF/LFM2.5-2.6B-F16.gguf", "[12e9, 16e9, 12e9]"),
             "set");
    CHECK(offered());
    page().eval("actions['delegator-get']()");
    CHECK_EQ(seated(), R"(["bartowski/Qwen_Qwen3-4B-Instruct-2507-GGUF/Qwen_Qwen3-4B-Instruct-2507-Q4_K_M.gguf"])");
    CHECK(page().eval("state.view") != "models");
    CHECK_EQ(page().eval("market().selected"), "");
    delegator_page_restored();

    // Not when the cards are too small for it (a quarter of them at most),
    // nor beside any quantization of it, nor beside a model nobody measured.
    CHECK_EQ(delegator_page(std::string("[") + lfm + "]", "LFM2.5-1.2B-Instruct-Q8_0.gguf", "[8e9]"), "set");
    CHECK(!offered());
    delegator_page_restored();
    CHECK_EQ(delegator_page(std::string("[") + lfm + "]", "Qwen_Qwen3-4B-Instruct-2507-Q8_0.gguf", "[24e9]"), "set");
    CHECK(!offered());
    delegator_page_restored();
    CHECK_EQ(delegator_page(std::string("[") + lfm + "]", "gpt-oss-20b-MXFP4.gguf", "[24e9]"), "set");
    CHECK(!offered());
    delegator_page_restored();

    // Another delegator chosen while it downloads is not overruled.
    CHECK_EQ(delegator_page(std::string("[") + lfm + "]", "LFM2.5-1.2B-Instruct-Q8_0.gguf", "[12e9]"), "set");
    CHECK(offered());
    page().eval("actions['delegator-get'](); state.config.router.model = 'mine.gguf';"
                " state.models.models.push({ name: 'Qwen3-4B-Instruct-2507-Q4_K_M.gguf', path: '/m/q.gguf',"
                " bytes: 2.5e9, format: 'gguf' }); seatWantedDelegator()");
    CHECK_EQ(seated(), "[]");
    delegator_page_restored();
}

TEST(a_model_is_condensed_from_the_create_tab) {
    // The list offers it beside New expert.
    CHECK(page().eval("(state.open.recipe = null, views.create())").find("data-act=\"condense-new\"")
          != std::string::npos);

    // The dialog: before a model is chosen, while it is measured, and with
    // every size, one suggested and one too big to be worth it.
    const std::string sizes =
        "{ path: '/models/flint-Q6_K.gguf', file: 'flint-Q6_K.gguf', bytes: 32.7e9, bits: 6.58,"
        "  quantization: 'Q6_K', elements: 39.8e9, fit: 'partial', options: ["
        "  { name: 'Q8_0', note: 'near original', bytes: 42.3e9, fit: 'large', worth: false },"
        "  { name: 'Q4_K_M', note: 'balanced', bytes: 24.2e9, fit: 'gpu', worth: true, recommended: true },"
        "  { name: 'Q2_K', note: 'large loss', bytes: 14.6e9, fit: 'gpu', worth: true }] }";
    const std::string models = "state.models = { directory: '/models', display: '/models', models: ["
                               "{ name: 'flint-Q6_K.gguf', path: '/models/flint-Q6_K.gguf', bytes: 32.7e9, format: 'gguf' },"
                               "{ name: 'mmproj-x.gguf', path: '/models/mmproj-x.gguf', bytes: 1e9, format: 'gguf' }] },";
    for (const std::string& modal : {
             std::string("{ kind: 'condense', path: '', sizes: null, pick: '', name: '', purpose: '', error: '' }"),
             std::string("{ kind: 'condense', path: '/models/flint-Q6_K.gguf', measuring: true, sizes: null, pick: '',"
                         " name: '', purpose: '', error: '' }"),
             std::string("{ kind: 'condense', path: '/models/flint-Q6_K.gguf', sizes: ") + sizes
                 + ", pick: 'Q4_K_M', name: 'flint Q4_K_M', purpose: '', error: '' }"}) {
        CHECK_EQ(drawn("(" + models + " modalView(" + modal + "))"), "ok");
    }
    const std::string drawnSizes = page().eval(
        "(" + models + " modalView({ kind: 'condense', path: '/models/flint-Q6_K.gguf', sizes: " + sizes
        + ", pick: 'Q4_K_M', name: 'flint Q4_K_M', purpose: '', error: '' }))");
    CHECK(drawnSizes.find("24.2 GB") != std::string::npos || drawnSizes.find("22.5 GB") != std::string::npos);
    CHECK(drawnSizes.find("Fits on GPU") != std::string::npos);
    CHECK(drawnSizes.find("already this small") != std::string::npos);   // Q8_0 from Q6_K
    CHECK(drawnSizes.find("title=\"Suggested\"") != std::string::npos);
    CHECK(drawnSizes.find("mmproj") == std::string::npos);                // a projector is no model
    // Nothing to condense to until a size is picked and it has a name.
    CHECK_EQ(page().eval("/data-act=\"cz-start\"\\s+disabled/.test((" + models
                         + " modalView({ kind: 'condense', path: '/models/flint-Q6_K.gguf', sizes: " + sizes
                         + ", pick: '', name: '', purpose: '', error: '' })))"), std::string("true"));

    // Named after the file, without its old size.
    CHECK_EQ(page().eval("condenseName('unsloth/flint/flint-Q6_K.gguf', 'Q4_K_M')"), std::string("flint Q4_K_M"));
    CHECK_EQ(page().eval("condenseName('gpt-oss-20b-MXFP4.gguf', 'IQ4_XS')"), std::string("gpt-oss-20b IQ4_XS"));
    CHECK_EQ(page().eval("condenseName('Big-UD-Q8_0-00001-of-00002.gguf', 'Q4_K_M')"), std::string("Big Q4_K_M"));

    // A condensed copy at every stage, opened: its own page, not the
    // fine-tune's method and data.
    for (const char* stage : {"draft", "training", "testing", "finished"}) {
        const std::string recipe = std::string("aRecipe('") + stage + "', { id: 'flint-" + stage + "', method: 'condense',"
            " base: { source: 'local', id: '/models/flint-Q6_K.gguf', path: '/models/flint-Q6_K.gguf', label: 'flint-Q6_K.gguf' },"
            " data: [], quantization: 'Q4_K_M', source_quantization: 'Q6_K', runs: 'gpu', export_bytes: 24e9,"
            " stage_text: '" + (std::string(stage) == "training" ? "condensing" : stage) + "', missing: [] })";
        const std::string page_html = page().eval(
            "(function () { var was = state.recipes; state.recipes = { memory: 6e9, recipes: [" + recipe + "] };"
            " state.open.recipe = 'flint-" + stage + "'; var out = views.create();"
            " state.recipes = was; state.open.recipe = null; return out; })()");
        CHECK(page_html.find("Q6_K") != std::string::npos);
        CHECK(page_html.find("QLoRA") == std::string::npos);
        CHECK(page_html.find("Fits on GPU") != std::string::npos);
        if (std::string(stage) == "training") {
            CHECK(page_html.find("CONDENSING") != std::string::npos);
        }
    }
}

TEST(a_fine_tune_shows_its_score_against_its_base) {
    // The recipe's page, with whatever its last run said about the records
    // it held out of training.
    const auto opened = [](const std::string& held_out) {
        return std::string(
                   "(function () { var was = state.recipes; state.recipes = { memory: 6e9, recipes: ["
                   " aRecipe('testing', { held_out: ") + held_out + " })] };"
               " state.open.recipe = 'kitchen-testing'; var out = views.create();"
               " state.recipes = was; state.open.recipe = null; return out; })()";
    };
    const std::string better = "{ records: 12, base: { loss: 2.314, perplexity: 10.11 },"
                               " tuned: { loss: 1.468, perplexity: 4.34 }, skipped: '', measured: true }";
    CHECK_EQ(drawn(opened(better)), std::string("ok"));
    const std::string scored = page().eval(opened(better));
    CHECK(scored.find("Held out") != std::string::npos);
    CHECK(scored.find("2.31 to 1.47") != std::string::npos);
    CHECK(scored.find("12 records never trained on") != std::string::npos);

    // Worse than the base it came from is said in red.
    const std::string worse = page().eval(opened(
        "{ records: 12, base: { loss: 1.2, perplexity: 3.3 }, tuned: { loss: 1.9, perplexity: 6.7 },"
        " skipped: '', measured: true }"));
    CHECK(worse.find("class=\"bad\"><span title=\"12 records") != std::string::npos);

    // Too little data to hold any out says so; a recipe from before scores
    // says nothing.
    const std::string small = "{ records: 0, base: { loss: 0, perplexity: 0 }, tuned: { loss: 0, perplexity: 0 },"
                              " skipped: 'too little data', measured: false }";
    CHECK_EQ(drawn(opened(small)), std::string("ok"));
    CHECK(page().eval(opened(small)).find("too little data") != std::string::npos);
    CHECK(page().eval(opened("undefined")).find("Held out") == std::string::npos);

    // During the run, the base's number as soon as it is known.
    const std::string running = page().eval(
        "(function () { var run = state.run; state.run = Object.assign({}, run, { held_out: { records: 12,"
        "  base: { loss: 2.314, perplexity: 10.11 }, tuned: { loss: 0, perplexity: 0 }, skipped: '', measured: false } });"
        " state.open.recipe = 'kitchen-training'; var out = views.create();"
        " state.run = run; state.open.recipe = null; return out; })()");
    CHECK(running.find("<span>Held out</span>2.31<") != std::string::npos);
}

TEST(a_new_recipe_on_the_page_starts_at_the_programs_learning_rate) {
    // The wizard's blank recipe and the program's are two writings of one
    // default (include/crucible/lab/recipe.hpp), and the wizard is where it
    // is shown: they must not drift apart.
    CHECK_EQ(page().eval("String(blankRecipe().learning_rate)"), std::string("0.0001"));
    const std::string hub = "{ query: '', items: [], searching: false, asked: false, error: '' }";
    const std::string shown = page().eval(
        "modalView({ kind: 'wizard', step: 4, recipe: blankRecipe(), hub: " + hub + ", dataHub: " + hub
        + ", toolHub: " + hub + ", fit: null })");
    CHECK(shown.find("Learning rate: 1.0e-4") != std::string::npos);
}

TEST(a_model_moved_into_a_subfolder_is_shown_as_itself_not_as_missing) {
    const std::string drawn = page().eval(
        "(function () { var m = state.models; state.models = { directory: '/m', display: '/m',"
        "  models: [{ name: 'Huggingface/GGUF/gpt-oss-20b.gguf', bytes: 1000, format: 'gguf' }] };"
        "  var out = modelSelect('gpt-oss-20b.gguf', '', {}) + '|' + modelSelect('gone.gguf', '', {});"
        "  state.models = m; return out; })()");
    const std::string moved = drawn.substr(0, drawn.find('|'));
    const std::string gone  = drawn.substr(drawn.find('|') + 1);
    CHECK(moved.find("value=\"Huggingface/GGUF/gpt-oss-20b.gguf\" selected") != std::string::npos);
    CHECK(moved.find("not in the models folder") == std::string::npos);
    CHECK(gone.find("not in the models folder") != std::string::npos);
    // Before the folder has been read, nothing is said to be missing from it.
    const std::string unread = page().eval(
        "(function () { var m = state.models; state.models = null;"
        "  var out = modelSelect('gone.gguf', '', {}); state.models = m; return out; })()");
    CHECK(unread.find("value=\"gone.gguf\" selected>gone.gguf</option>") != std::string::npos);
    CHECK(unread.find("not in the models folder") == std::string::npos);
}

TEST(a_load_that_does_not_say_how_far_along_it_is_turns_rather_than_counts) {
    const std::string spinning = page().eval("ring(-1)");
    CHECK(spinning.find("animateTransform") != std::string::npos);
    CHECK(spinning.find("%") == std::string::npos);
    CHECK(page().eval("ring(0.5)").find(">50%<") != std::string::npos);
}

TEST(the_box_has_who_answers_how_hard_it_thinks_auto_and_an_arrow) {
    const char* const open_box =
        "(function (menu) { var busy = state.snapshot.busy, m = state.menu;"
        " state.snapshot.busy = false; state.menu = menu;"
        " state.snapshot.reasoning_effort = 'high';"
        " var out = views.chat(); state.snapshot.busy = busy; state.menu = m;"
        " return out; })";
    const std::string shut = page().eval(std::string(open_box) + "(null)");
    CHECK(shut.find("data-act=\"route-menu\"") != std::string::npos);
    CHECK(shut.find(">Delegator<") != std::string::npos);
    CHECK(shut.find(">High effort<") != std::string::npos);
    CHECK(shut.find(">Auto off<") != std::string::npos);
    CHECK(shut.find("class=\"send\"") != std::string::npos);
    // No hover text on Send, Auto or the effort menu: what each is, is on it.
    CHECK(shut.find("class=\"send\" aria-label=\"Send\" >") != std::string::npos
          || shut.find("class=\"send\" aria-label=\"Send\"") != std::string::npos);
    CHECK(shut.find("(Enter)") == std::string::npos);
    CHECK(shut.find("Edits apply as they are made") == std::string::npos);
    CHECK(shut.find("How hard a reasoning model thinks") == std::string::npos);
    CHECK(shut.find(">Send<") == std::string::npos);

    const std::string route = page().eval(std::string(open_box) + "('route:chat')");
    CHECK(route.find(">Delegator<") != std::string::npos);
    CHECK(route.find("mi-hint") == std::string::npos);
    CHECK(route.find("data-act=\"route-pick\"") != std::string::npos);
    CHECK(route.find("data-value=\"physics\"") != std::string::npos);
    // With the delegator, the box's own effort: every level there is, for
    // whichever expert it chooses, and a thinking switch.
    const std::string effort = page().eval(std::string(open_box) + "('effort:chat')");
    CHECK(effort.find(">EFFORT<") != std::string::npos);
    CHECK(effort.find("data-act=\"effort-pick\"") != std::string::npos);
    CHECK(effort.find("data-value=\"low\"") != std::string::npos);
    CHECK(effort.find("data-value=\"xhigh\"") != std::string::npos);
    CHECK(effort.find(">Extra high<") != std::string::npos);
    CHECK(effort.find("data-value=\"max\"") != std::string::npos);
    CHECK(shut.find("data-act=\"thinking-toggle\"") != std::string::npos);

    // With an expert chosen, exactly what its model takes. GPT OSS's three,
    // and thinking it cannot turn off, held on.
    const char* const chosen =
        "(function (profile, menu) { var key = profileKey('physics');"
        " profiles[key] = profile; state.route = 'physics'; state.menu = menu;"
        " var out = views.chat(); state.route = ''; state.menu = null; delete profiles[key];"
        " return out; })";
    const std::string oss = page().eval(std::string(chosen)
        + "({levels: ['low', 'medium', 'high'], standard: 'medium', thinking: 'always'}, 'effort:chat')");
    CHECK(oss.find("data-value=\"high\"") != std::string::npos);
    CHECK(oss.find("data-value=\"xhigh\"") == std::string::npos);
    CHECK(oss.find("data-value=\"max\"") == std::string::npos);
    CHECK(oss.find("title=\"Always thinks\"") != std::string::npos);
    // The box's high, as the level it comes to on this model, is the default.
    CHECK(oss.find(">High effort<") != std::string::npos);
    // Claude's five, and a switch that switches.
    const std::string claude = page().eval(std::string(chosen)
        + "({levels: ['low', 'medium', 'high', 'xhigh', 'max'], standard: '', thinking: 'optional',"
          " thinks_unasked: true}, 'effort:chat')");
    CHECK(claude.find("data-value=\"max\"") != std::string::npos);
    CHECK(claude.find("data-act=\"thinking-toggle\"") != std::string::npos);
    CHECK(claude.find("title=\"Always thinks\"") == std::string::npos);
    CHECK(claude.find(">Thinking<") != std::string::npos);
    // Its levels not known yet, while they are looked up: the menu and the
    // switch stay as they were for the last one, rather than leave the box and
    // come back a quarter of a second later.
    const std::string asking = page().eval(
        "(function () { state.route = 'physics'; var ask = call; call = function () { return new Promise(function () {}); };"
        " delete profiles[profileKey('physics')]; delete profileAsked[profileKey('physics')];"
        " var out = views.chat(); state.route = ''; call = ask; return out; })()");
    CHECK(asking.find("data-act=\"thinking-toggle\"") != std::string::npos);
    CHECK(asking.find("data-act=\"effort-menu\"") != std::string::npos);
    CHECK(asking.find(">Thinking<") != std::string::npos);
    // A model with neither: no menu and no switch.
    const std::string plain = page().eval(std::string(chosen) + "({levels: [], standard: '', thinking: 'none'}, null)");
    CHECK(plain.find("data-act=\"effort-menu\"") == std::string::npos);
    CHECK(plain.find("data-act=\"thinking-toggle\"") == std::string::npos);
    CHECK_EQ(drawn(std::string(chosen) + "({levels: ['low', 'high'], standard: 'low', thinking: 'optional'}, 'effort:chat')"),
             "ok");

    // The first word typed loads whoever will read it, once for each prompt:
    // not a model that is in memory, one whose file is gone, or a provider's.
    CHECK_EQ(page().eval(R"JS((function () {
      var was = state.snapshot, ask = call, grow = growComposer, asked = [];
      growComposer = function () {};
      call = function (name, params) { asked.push(name + ':' + params.expert + ':' + params.load); return Promise.resolve({}); };
      var type = function (text, target, more) {
        state.route = target;
        state.snapshot = Object.assign({}, was, { busy: false, local_models: [], turns: was.turns.slice() }, more || {});
        actions['composer-grow']({ value: text, style: {}, scrollHeight: 20 });
      };
      typingLoaded = '';
      type(' ', 'physics');
      type('w', 'physics');
      type('wh', 'physics');
      type('w', '');
      type('w', 'physics', { session: 'b', busy: true });
      type('w', 'physics', { session: 'c', local_models: [{ seat: 'physics' }] });
      type('w', '', { session: 'd', local_models: [{ delegator: true }] });
      type('w', 'claude', { session: 'e' });
      type('w', 'physics', { session: 'f', local_models: [{ seat: 'physics', delegator: true }] });
      call = ask; growComposer = grow; state.snapshot = was; state.route = ''; typingLoaded = ''; keepDraft('');
      return asked.join(' '); })())JS"),
             "route.pick:physics:true route.pick::true route.pick:physics:true");

    // A seat chosen in the menu is where a prompt goes; one that has lost its
    // model sends prompts back to the delegator.
    CHECK_EQ(page().eval("(state.route = 'physics', routeTarget())"), "physics");
    CHECK_EQ(page().eval("(state.route = 'nobody', routeTarget())"), "");
    page().eval("(state.route = '')");
    // And where one asked again goes.
    CHECK_EQ(page().eval(R"JS((function () {
      var ask = call, asked = [];
      call = function (name, params) { asked.push(name + ' ' + JSON.stringify(params)); return Promise.resolve({}); };
      ['physics', ''].forEach(function (id) { state.route = id; actions['turn-retry']({ dataset: { index: '2' } }); });
      call = ask; state.route = '';
      return asked.join(' '); })())JS"),
             R"(turn.retry {"index":2,"expert":"physics","route":"physics"} turn.retry {"index":2,"expert":"","route":""})");
    CHECK(page().eval("(state.snapshot.auto_edits = true, views.chat())").find(">Auto on<") != std::string::npos);
    page().eval("(state.snapshot.auto_edits = false)");
}

TEST(what_a_model_takes_is_asked_again_when_it_was_not_settled_or_its_provider_changed) {
    const std::string first = page().eval(R"JS(
      (function () {
        window.__keptCall = call; window.__keptRender = render; window.__keptConfig = state.config;
        state.config = { experts: [{ id: 'claude', model: 'claude-opus-5-5', provider: 'anthropic' }],
                         providers: [{ id: 'anthropic', kind: 'anthropic', has_key: true }] };
        window.__asked = []; window.__answers = [];
        render = function () {};
        call = function (method, params) {
          if (method !== 'reasoning.profile') return Promise.resolve({});
          window.__asked.push(params.expert);
          return new Promise(function (ok, fail) { window.__answers.push({ ok: ok, fail: fail }); });
        };
        forgetProfiles();
        return String(profileOf('claude'));
      })())JS");
    // Nothing to draw while it is first asked, and asked once.
    CHECK_EQ(first, "null");
    page().eval("profileOf('claude')");
    CHECK_EQ(page().eval("String(window.__asked.length)"), "1");
    // An answer that is not settled is drawn, and asked for again only a
    // while later.
    page().eval("window.__answers[0].ok({ levels: [], thinking: 'none', standard: '', settled: false })");
    CHECK_EQ(page().eval("String(profileOf('claude').settled)"), "false");
    CHECK_EQ(page().eval("String(window.__asked.length)"), "1");
    page().eval("profileAsked[profileKey('claude')] = Date.now() - 60000");
    CHECK_EQ(page().eval("String(profileOf('claude').settled)"), "false");
    CHECK_EQ(page().eval("String(window.__asked.length)"), "2");
    // A settled one is kept.
    page().eval("window.__answers[1].ok({ levels: ['low', 'medium', 'high'], thinking: 'optional', standard: 'high',"
                " settled: true })");
    page().eval("profileAsked[profileKey('claude')] = Date.now() - 60000");
    CHECK_EQ(page().eval("profileOf('claude').levels.join(',')"), "low,medium,high");
    CHECK_EQ(page().eval("String(window.__asked.length)"), "2");
    // A provider at another address is asked about anew, and a failure to
    // answer is drawn as nothing and asked again later.
    page().eval("state.config.providers[0].base_url = 'https://gateway.example/anthropic'");
    CHECK_EQ(page().eval("String(profileOf('claude'))"), "null");
    CHECK_EQ(page().eval("String(window.__asked.length)"), "3");
    page().eval("window.__answers[2].fail(new Error('Scripted could not be reached'))");
    CHECK_EQ(page().eval("String(profileOf('claude').settled)"), "false");
    // A key typed again looks the same from here: saving a provider forgets
    // them all, and an answer to a question asked before that is not kept.
    page().eval("forgetProfiles()");
    CHECK_EQ(page().eval("String(profileOf('claude'))"), "null");
    CHECK_EQ(page().eval("String(window.__asked.length)"), "4");
    page().eval("forgetProfiles(); window.__answers[3].ok({ levels: ['max'], thinking: 'always', standard: '',"
                " settled: true })");
    CHECK_EQ(page().eval("String(profiles[profileKey('claude')])"), "undefined");
    page().eval("(state.config = window.__keptConfig, forgetProfiles(), call = window.__keptCall,"
                " render = window.__keptRender)");
}

TEST(a_turn_still_arriving_says_what_it_is_doing_and_shows_what_it_writes) {
    // With its expert seated: a seat still loading says that instead.
    const char* const with =
        "(function (activity) { var s = state.snapshot, a = s.activity, b = s.busy,"
        " seat = s.experts.find(function (e) { return e.id === 'physics'; }),"
        " phase = seat.phase; s.activity = activity; s.busy = true; seat.phase = 'active'; sayAfresh('step');"
        " var out = views.chat(); s.activity = a; s.busy = b; seat.phase = phase; return out; })";
    // Reading a long prompt, and how far through, beside the expert's name:
    // the figure in the ring, and the time it has taken.
    const std::string reading = page().eval(std::string(with)
        + "({kind: 'read', label: 'Reading the prompt', since: Date.now() - 5000, progress: 0.42})");
    const std::string header = live_header(reading);
    CHECK(header.find("◆ Physics") != std::string::npos);
    CHECK(header.find("Reading the prompt") != std::string::npos);
    CHECK(header.find("class=\"ring\"") != std::string::npos);
    CHECK(header.find(">42%<") != std::string::npos);
    CHECK(header.find("class=\"elapsed\" data-since=") != std::string::npos);
    CHECK(header.find(">5s<") != std::string::npos);
    // And nothing of it at the foot of the turn any more.
    CHECK(reading.find("class=\"doing\"") == std::string::npos);
    // Thinking: nothing measures it, so the ring turns.
    const std::string thinking = live_header(page().eval(std::string(with)
        + "({kind: 'think', label: 'Thinking', since: Date.now() - 12000})"));
    CHECK(thinking.find(">Thinking<") != std::string::npos);
    CHECK(thinking.find("animateTransform") != std::string::npos);
    CHECK(thinking.find(">12s<") != std::string::npos);
    // A file being written through a call: its name, how much, and its last
    // lines, colored as what it is.
    const std::string writing_file = std::string(with)
        + "({kind: 'write', label: 'Writing', detail: 'index.html', since: 1, bytes: 2048, lines: 3,"
          " tail: '<html>\\n<body>\\n</body>', language: 'index.html'})";
    const std::string writing = page().eval(writing_file);
    const std::string writing_header = live_header(writing);
    CHECK(writing_header.find(">Writing<") != std::string::npos);
    CHECK(writing_header.find(">index.html<") != std::string::npos);
    CHECK(writing_header.find(">2.0 KB<") != std::string::npos);
    CHECK(writing_header.find(">3 lines<") != std::string::npos);
    // Its last lines at the foot, where they arrive.
    CHECK(writing.find("doing-tail") != std::string::npos);
    CHECK(writing_header.find("doing-tail") == std::string::npos);
    CHECK(writing.find("<body>") == std::string::npos);   // the file's text, never markup
    CHECK_EQ(drawn(writing_file), "ok");
    // A command, and what it has printed so far.
    const std::string command = std::string(with)
        + "({kind: 'run', label: 'Running', detail: 'python make_pdf.py', since: 1, lines: 2,"
          " tail: 'page 1\\npage 2\\n', language: 'shell'})";
    const std::string running = page().eval(command);
    CHECK(live_header(running).find("python make_pdf.py") != std::string::npos);
    CHECK(running.find("doing-tail output") != std::string::npos);
    CHECK(running.find("page 2") != std::string::npos);
    CHECK_EQ(drawn(command), "ok");
    // Nothing once the turn is over.
    CHECK(page().eval("(function () { var s = state.snapshot, a = s.activity;"
                      " s.activity = {kind: 'read', label: 'Reading the prompt', since: 1};"
                      " var busy = s.busy; s.busy = false; var out = views.chat(); s.busy = busy; s.activity = a;"
                      " return out; })()").find("Reading the prompt") == std::string::npos);
}

TEST(what_came_from_a_model_is_never_markup) {
    // A notice, a prompt and a blurb, each with markup in it.
    const std::string chat = page().eval("views.chat()");
    const std::string top = page().eval("topView()");
    CHECK(chat.find("<b>not markup</b>") == std::string::npos);
    CHECK(top.find("<b>not markup</b>") == std::string::npos);
    CHECK(top.find("&lt;b&gt;not markup&lt;/b&gt;") != std::string::npos);
    CHECK(chat.find("sky &lt;blue&gt;") != std::string::npos);
    CHECK(page().eval("(state.settingsPage = 'experts', views.settings())").find("&quot;fields&quot;")
          != std::string::npos);
}

TEST(every_dialog_draws) {
    for (const char* modal : {
             "{ kind: 'trust', path: '/home/me/x' }",
             "{ kind: 'confirm', title: 'Sure?', body: 'It goes.', yes: 'Yes', no: 'No' }",
             "{ kind: 'new-expert', name: 'Rust', description: 'async', model: 'physics.gguf', provider: '' }",
             "{ kind: 'new-expert', name: 'C', description: 'd', model: 'claude-opus-5-5', provider: 'anthropic', error: 'taken' }",
             "{ kind: 'provider', id: '', name: '', preset: 'DeepSeek', base_url: 'https://api.deepseek.com/v1', api_key: '', model: '', listed: [] }",
             "{ kind: 'provider', id: 'anthropic', name: 'Anthropic', preset: '', base_url: 'https://api.anthropic.com', api_key: '', model: 'claude-opus-5-5', listed: ['claude-opus-5-5', 'claude-haiku-4-5'], has_key: true, note: 'listed' }",
             "{ kind: 'browser', wanted: { folder: true, title: 'Choose' }, path: '/home', "
             "  listing: { path: '/home', parent: '/', home: '/home/me', entries: ['me'], files: [{ name: 'a.gguf', bytes: 5 }] } }",
             "{ kind: 'browser', wanted: { title: 'Choose' }, path: '', listing: null }",
             "{ kind: 'tester', id: 'kitchen-testing', name: 'Kitchen', file: '/lab/k.gguf', seat: 'lab-test', from: 1 }",
         }) {
        const std::string result = drawn(std::string("modalView(") + modal + ")");
        CHECK_EQ(result, "ok");
        if (result != "ok") {
            std::printf("      for %s\n", modal);
        }
    }
    // SmolLM2's 134,515,008 weights are a size people say, and not
    // "0.134515008B", in the list, on its page, in a search and in the field.
    CHECK_EQ(page().eval(R"JS((function () {
      var small = aRecipe('draft', { parameters_b: 0.134515008 });
      var hub = { query: 'q', items: [{ id: 'a/b', downloads: 1, parameters_b: 0.134515008 }], searching: false, asked: true, error: '' };
      var pages = [specLine(small), createDetail(small), modalView({ kind: 'wizard', step: 1, recipe: small, hub: hub, dataHub: hub, toolHub: hub })];
      return pages.map(function (page) {
        var one = page.replace(/data-params="[^"]*"/g, '');   // what Use hands on, which nobody reads
        return (/0\.1345/.test(one) ? 'raw' : 'ok') + (/135M|"0\.135"/.test(one) ? '' : ' without it');
      }).join(' '); })())JS"),
             "ok ok ok");
    // The wizard, at each of its six steps, on a recipe with something chosen
    // and on an empty one.
    for (int step = 0; step < 6; ++step) {
        for (const char* recipe : {"aRecipe('draft')", "blankRecipe()"}) {
            const std::string hub = "{ query: 'q', items: [{ id: 'a/b', downloads: 1500, parameters_b: 1.2, gated: true }],"
                                    " searching: false, asked: true, error: '' }";
            const std::string result = drawn(
                "modalView({ kind: 'wizard', step: " + std::to_string(step) + ", recipe: " + recipe
                + ", hub: " + hub + ", dataHub: " + hub + ", toolHub: " + hub
                + ", fit: { methods: { qlora: { known: true, possible: true, needed: 4e9, have: 6e9 },"
                  " lora: { known: true, possible: false, needed: 9e9, have: 6e9 } },"
                  " sizes: { Q4_K_M: 8e8, Q8_0: 13e8 }, memory: 6e9 } })");
            CHECK_EQ(result, "ok");
            if (result != "ok") {
                std::printf("      at step %d of %s\n", step, recipe);
            }
        }
    }
}

// --- escaping ---------------------------------------------------------

TEST(escape_closes_the_tags_that_would_otherwise_open) {
    CHECK_EQ(js().eval("escape('<b>&</b>')"), "&lt;b&gt;&amp;&lt;/b&gt;");
    CHECK_EQ(js().eval("escape(null)"), "");
    CHECK_EQ(js().eval("escape(undefined)"), "");
    CHECK_EQ(js().eval("escape(7)"), "7");
}

// --- markdown ---------------------------------------------------------
    //
    // The block set util/markdown.hpp had, asked of the renderer that replaced
    // it.

TEST(headings_lists_and_rules_are_recognized) {
    const std::string source =
        "## What a pointer is\n\n"
        "- a memory address\n- a reference tool\n\n"
        "1. first\n2) second\n\n"
        "> quoted\n---\nordinary prose\n";
    CHECK(has("markdown(" + lit(source) + ")", "<h2>What a pointer is</h2>"));
    CHECK(has("markdown(" + lit(source) + ")", "<ul><li>a memory address</li>"
                                               "<li>a reference tool</li></ul>"));
    // Both ways a model numbers a list, and they are one list either way.
    CHECK(has("markdown(" + lit(source) + ")", "<ol><li>first</li><li>second</li></ol>"));
    CHECK(has("markdown(" + lit(source) + ")", "<blockquote>"));
    CHECK(has("markdown(" + lit(source) + ")", "<hr>"));
    CHECK(has("markdown(" + lit(source) + ")", "<p>ordinary prose</p>"));
}

TEST(a_table_is_recognized_by_the_row_under_its_header) {
    const std::string source =
        "| Planet | Radius (km) | Moons |\n"
        "|--------|------------:|:-----:|\n"
        "| Mercury | 2,440 | 0 |\n"
        "| Mars | 3,390 | 2 |\n";
    const std::string call = "markdown(" + lit(source) + ")";
    CHECK(has(call, "<table>"));
    CHECK(has(call, "<th>Planet</th>"));
    // The alignment the delimiter row asked for: right for the radius,
    // centered for the moons, and nothing said about the name.
    CHECK(has(call, "<th style=\"text-align:right\">Radius (km)</th>"));
    CHECK(has(call, "<th style=\"text-align:center\">Moons</th>"));
    // A thousands separator is not markup.
    CHECK(has(call, "<td style=\"text-align:right\">2,440</td>"));
    CHECK(has(call, "<td>Mars</td>"));
    CHECK_EQ(js().eval(call + ".match(/<tr>/g).length"), "3");
}

TEST(a_line_with_a_pipe_in_it_is_not_a_table) {
    // The failure this guards: an answer about shell pipelines is full of
    // pipes, and turning one into a one-row table would be worse than leaving
    // the pipes alone. What makes a table is the delimiter row under it.
    for (const char* prose : {"run `ls | grep foo` to filter",
                              "the options are a | b | c",
                              "| not | a | table |"}) {
        CHECK_EQ(js().eval("markdown(" + lit(prose) + ").includes('<table>')"), "false");
    }
}

TEST(a_table_without_outer_pipes_is_still_a_table) {
    // GitHub-flavored markdown allows them to be left off, and models do.
    const std::string call = "markdown('a | b\\n--- | ---\\n1 | 2\\n')";
    CHECK(has(call, "<table>"));
    CHECK(has(call, "<th>a</th>"));
    CHECK(has(call, "<td>2</td>"));
}

TEST(a_table_ends_where_its_rows_do) {
    CHECK(has("markdown('| a | b |\\n|---|---|\\n| 1 | 2 |\\nback to prose\\n')",
              "</table><p>back to prose</p>"));
}

TEST(a_code_block_says_what_it_is_and_can_be_copied) {
    // What language at the top, a Copy button beside it, and the code alone:
    // no gutter of numbers, no count of lines.
    const std::string call = "markdown('```python\\na = 1\\nb = 2\\n```')";
    CHECK(has(call, "<span class=\"lang\">python</span>"));
    CHECK(has(call, "data-act=\"copy\""));
    CHECK(has(call, ">Copy</span>"));
    CHECK(!has(call, "code-gutter"));
    CHECK(!has(call, "2 lines"));
    // The code is the fence's lines and nothing else.
    CHECK_EQ(js().eval(call + ".match(/<code>([\\s\\S]*)<\\/code>/)[1].replace(/<[^>]*>/g, '')"),
             "a = 1\nb = 2");
}

TEST(a_fenced_block_is_code_all_the_way_to_its_close) {
    const std::string source =
        "Here:\n```python\n# not a heading\n- not a bullet\n**not bold**\n```\ndone\n";
    const std::string call = "markdown(" + lit(source) + ")";
    // Nothing inside a fence is markup, which is the point of a fence.
    CHECK_EQ(js().eval(call + ".includes('<h1>')"), "false");
    CHECK_EQ(js().eval(call + ".includes('<li>')"), "false");
    CHECK_EQ(js().eval(call + ".includes('<strong>')"), "false");
    CHECK(has(call, "<p>Here:</p>"));
    CHECK(has(call, "<p>done</p>"));
    CHECK(has(call, "python"));
}

TEST(code_keeps_its_indentation) {
    // Re-flowed code is code that no longer runs. (An unlabeled block of
    // Python is colored as Python now, so the keyword is in a span.)
    CHECK(has("markdown('```\\ndef f():\\n    return 1\\n```\\n')", "\n    <span class=\"tok-key\">return</span>"));
    CHECK(has("markdown('```text\\nfirst\\n    indented\\n```\\n')", "\n    indented"));
}

TEST(inline_styling_is_split_into_runs) {
    // A numbered list with blank lines between its items keeps counting.
    const std::string loose = js().eval("markdown('1. first\\n\\n2. second\\n\\n3. third')");
    CHECK(loose.find("<ol><li>first</li></ol>") != std::string::npos);
    CHECK(loose.find("<ol start=\"2\"><li>second</li></ol>") != std::string::npos);
    CHECK(loose.find("<ol start=\"3\"><li>third</li></ol>") != std::string::npos);
    // Bold and italics go around a code span, with what is in it left alone.
    CHECK(has("markdown('1. **Created `a.html`** - a page')", "<strong>Created <code>a.html</code></strong>"));
    CHECK(has("markdown('see *the `x` flag* here')", "<em>the <code>x</code> flag</em>"));
    CHECK(has("markdown('`a ** b` and `c ** d`')", "<code>a ** b</code> and <code>c ** d</code>"));
    CHECK_EQ(js().eval("markdown('**`a`** b').includes('**')"), "false");
    const std::string call = "markdown('plain **bold** and `code` and *italic*')";
    CHECK(has(call, "<strong>bold</strong>"));
    CHECK(has(call, "<code>code</code>"));
    CHECK(has(call, "<em>italic</em>"));
    // And the markers themselves are gone.
    CHECK_EQ(js().eval(call + ".replace(/<[^>]*>/g,'')"), "plain bold and code and italic");
}

TEST(a_lone_asterisk_is_not_the_start_of_anything) {
    // An expert writing "3 * 4" or a footnote marker must not turn the rest of
    // the line italic and lose the character while doing it.
    for (const char* line : {"3 * 4 = 12", "see note *", "a_b_c and snake_case"}) {
        const std::string call = "markdown(" + lit(line) + ")";
        CHECK_EQ(js().eval(call + ".includes('<em>')"), "false");
        CHECK_EQ(js().eval(call + ".replace(/<[^>]*>/g,'')"), line);
    }
}

TEST(inline_code_is_not_searched_for_markup) {
    const std::string call = "markdown('use `a ** b` for powers')";
    CHECK_EQ(js().eval(call + ".includes('<strong>')"), "false");
    CHECK_EQ(js().eval(call + ".replace(/<[^>]*>/g,'')"), "use a ** b for powers");
}

TEST(text_with_no_markdown_in_it_survives_unchanged) {
    // The regression that matters: a model that writes plain prose must come
    // out exactly as it went in.
    const std::string plain = "Water boils at 100 C. That is 212 F, at sea level.";
    CHECK_EQ(js().eval("markdown(" + lit(plain) + ")"), "<p>" + plain + "</p>");
}

TEST(a_fence_written_any_way_people_write_one_is_code_and_never_hangs) {
    // ```c++ once matched neither the fence nor the paragraph, and the loop
    // that reads the lines never moved on: the window stopped mid-reply, and
    // again every time that chat was opened.
    for (const char* src : {"```c++\nint x;\n```", "```c#\nvar x;\n```", "``` python\nx = 1\n```",
                            "````\ncode\n````", "```js title=x\nlet a;\n```", "> ```c++\n> int x;",
                            "~~~\nplain\n~~~", "text\n```c+"}) {
        const std::string html = js().eval("markdown(" + nlohmann::json(src).dump() + ")");
        CHECK(html.find("class=\"code\"") != std::string::npos);
    }
    CHECK_EQ(js().eval(R"(markdown('# Heading\r\ntext'))"), "<h1>Heading</h1><p>text</p>");
    CHECK(js().eval(R"(markdown('```c++\nint x;\n```'))").find("c++") != std::string::npos);
    // A fence closes at a line of its own mark, at least as long: a ```bash
    // inside a ````markdown block is part of the block, not its end.
    const std::string nested = js().eval(R"(markdown('````markdown\n```bash\nls\n```\n````\nafter'))");
    CHECK(nested.find("```bash") != std::string::npos);
    CHECK(nested.find("<p>after</p>") != std::string::npos);
}

TEST(math_without_katex_shows_its_tex) {
    // A build that could not fetch KaTeX, and this file loaded on its own:
    // the formula is still found and shown as what it says, not as markup.
    const std::string html = js().eval(R"(markdown('Energy is $E = mc^2$.'))");
    CHECK(html.find("<code class=\"math-source\">E = mc^2</code>") != std::string::npos);
    CHECK(html.find("katex") == std::string::npos);
}

#if defined(CRUCIBLE_HAS_KATEX_JS)
TEST(katex_loads_ahead_of_render_js) {
    CHECK(js_math().load_error().empty());
    if (!js_math().load_error().empty()) {
        std::printf("      %s\n", js_math().load_error().c_str());
    }
    CHECK_EQ(js_math().eval("typeof katex.renderToString"), "function");
}

TEST(math_is_typeset_in_a_line_and_on_lines_of_its_own) {
    auto has = [](const std::string& html, const char* what) {
        return html.find(what) != std::string::npos;
    };
    const std::string line = js_math().eval(R"(markdown('Energy is $E = mc^2$ and \\(\\pi r^2\\) too.'))");
    CHECK(has(line, "class=\"katex\""));
    CHECK(has(line, "<annotation encoding=\"application/x-tex\">E = mc^2</annotation>"));
    CHECK(has(line, "<annotation encoding=\"application/x-tex\">\\pi r^2</annotation>"));

    const std::string block = js_math().eval(R"(markdown('So:\n\n$$\n\\int_0^1 x\\,dx\n$$\n\nDone.'))");
    CHECK(has(block, "<div class=\"math\">"));
    CHECK(has(block, "katex-display"));
    CHECK(has(block, "<p>Done.</p>"));

    const std::string brackets = js_math().eval(R"(markdown('\\[\n\\sum_{n=1}^\\infty \\frac{1}{n^2}\n\\]'))");
    CHECK(has(brackets, "<div class=\"math\">"));
    const std::string aligned = js_math().eval(R"(markdown('\\begin{align}\na &= b \\\\\nc &= d\n\\end{align}'))");
    CHECK(has(aligned, "<div class=\"math\">"));
    CHECK(!has(aligned, "katex-error"));
}

TEST(a_dollar_that_is_money_stays_money) {
    // Pandoc's rule: "$5, or $10" is two prices, not a formula reading
    // "5, or ". Code keeps its dollars, and \$ is a dollar sign.
    const std::string money = js_math().eval(R"(markdown('It costs $5, or $10 with tax.'))");
    CHECK_EQ(money, "<p>It costs $5, or $10 with tax.</p>");
    CHECK_EQ(js_math().eval(R"(markdown('Set $HOME and $PATH first.'))"),
             "<p>Set $HOME and $PATH first.</p>");
    CHECK_EQ(js_math().eval(R"(markdown('Use `$x$` as is.'))"), "<p>Use <code>$x$</code> as is.</p>");
    CHECK_EQ(js_math().eval(R"(markdown('Price \\$5 and \\$10.'))"), "<p>Price $5 and $10.</p>");
}

TEST(math_is_not_emphasis_and_emphasis_can_hold_math) {
    // In $a_1 + b_2$ the underscores are subscripts. Lifted out before the
    // emphasis runs, so they do not become italics -- and bold around a
    // formula still holds it.
    const std::string html = js_math().eval(R"(markdown('Sum $a_1 + b_2$ and *this* stays.'))");
    std::size_t ems = 0;
    for (std::size_t at = html.find("<em>"); at != std::string::npos; at = html.find("<em>", at + 1)) {
        ++ems;
    }
    CHECK_EQ(ems, std::size_t{1});
    CHECK(html.find("<em>this</em>") != std::string::npos);
    const std::string bold = js_math().eval(R"(markdown('**The value $x$ is 3**'))");
    CHECK(bold.find("<strong>The value <span class=\"katex\">") != std::string::npos);
}

TEST(a_formula_still_arriving_shows_its_tex_until_it_closes) {
    // Drawn half-written, it would flash red with every token.
    const std::string open = js_math().eval(R"(markdown('Here:\n\n$$\n\\frac{a}{'))");
    CHECK(open.find("<pre class=\"math-pending\">$$\n\\frac{a}{</pre>") != std::string::npos);
    CHECK(open.find("katex") == std::string::npos);
    // A stray $$ with a long reply after it is text, not a formula that
    // swallowed the rest of the answer.
    std::string stray = "$$";
    for (int i = 0; i < 80; ++i) {
        stray += "\\nline";
    }
    const std::string text = js_math().eval("markdown('" + stray + "')");
    CHECK(text.find("math-pending") == std::string::npos);
}

TEST(a_formula_that_will_not_parse_is_shown_not_thrown) {
    const std::string html = js_math().eval(R"(markdown('Broken $\\frac{1}{$ here.'))");
    CHECK(html.find("katex-error") != std::string::npos);
    CHECK(html.find("here.") != std::string::npos);
}
#endif

TEST(markdown_never_lets_a_tag_through_from_the_model) {
    // A reply is text that chose some emphasis, not a document that brings
    // its own HTML.
    CHECK(has("markdown('a <script>x</script> b')", "&lt;script&gt;"));
    CHECK_EQ(js().eval("markdown('<img src=x onerror=y>').includes('<img')"), "false");
    CHECK_EQ(js().eval("markdown('| <b>x</b> |\\n|---|\\n| y |').includes('<b>')"), "false");
}

TEST(a_fence_still_open_renders_as_code) {
    // A reply mid-stream has an opening fence and no closing one, and it
    // should read as code for the whole time it is arriving.
    CHECK(has("markdown('```c\\nint x;')", "class=\"code\""));
    // The text is there, in pieces: the lexer has colored `int` by now.
    CHECK_EQ(js().eval("markdown('```c\\nint x;').includes('int')"), "true");
}

// --- syntax coloring --------------------------------------------------
    //
    // Carried over from tests/test_syntax.cpp.

TEST(c_and_c_keywords_types_numbers) {
    CHECK(has(highlight("const int x = 42;", "cpp"), "<span class=\"tok-key\">const</span>"));
    CHECK(has(highlight("const int x = 42;", "cpp"), "<span class=\"tok-typ\">int</span>"));
    CHECK(has(highlight("const int x = 42;", "cpp"), "<span class=\"tok-num\">42</span>"));
    CHECK(has(highlight("#include <string>", "c"),   "<span class=\"tok-key\">#include</span>"));
}

TEST(comments_to_the_end_of_the_line_and_block_comments_past_it) {
    CHECK(has(highlight("f(); // note", "cpp"), "<span class=\"tok-com\">// note</span>"));
    CHECK(has(highlight("/* two\nlines */ x", "cpp"),
              "<span class=\"tok-com\">/* two\nlines */</span>"));
    CHECK(has(highlight("x = 1  # note", "py"), "<span class=\"tok-com\"># note</span>"));
    CHECK(has(highlight("-- note", "sql"), "<span class=\"tok-com\">-- note</span>"));
}

TEST(strings_including_the_escaped_quote_that_does_not_end_one) {
    CHECK(has(highlight("s = \"hi\";", "cpp"), "<span class=\"tok-str\">&quot;hi&quot;</span>"));
    CHECK(has(highlight("s = \"a\\\"b\";", "cpp"), "a\\&quot;b"));
    CHECK(has(highlight("`a${b}c`", "ts"), "<span class=\"tok-str\">`a${b}c`</span>"));
}

TEST(python_s_triple_quotes_outlive_their_line) {
    CHECK(has(highlight("\"\"\"doc\nstring\"\"\"", "python"),
              "<span class=\"tok-str\">&quot;&quot;&quot;doc\nstring&quot;&quot;&quot;</span>"));
    CHECK(has(highlight("def f(x):", "py"), "<span class=\"tok-key\">def</span>"));
}

TEST(shell_variables) {
    CHECK(has(highlight("echo $HOME", "bash"), "<span class=\"tok-var\">$HOME</span>"));
    CHECK(has(highlight("echo ${A:-b} x", "sh"), "<span class=\"tok-var\">${A:-b}</span>"));
}

TEST(sql_and_cmake_are_case_folded) {
    CHECK(has(highlight("select a from t", "sql"), "<span class=\"tok-key\">select</span>"));
    CHECK(has(highlight("SELECT a FROM t", "sql"), "<span class=\"tok-key\">SELECT</span>"));
    CHECK(has(highlight("set(X 1)", "cmake"),      "<span class=\"tok-key\">set</span>"));
}

TEST(a_diff_is_colored_by_its_first_column) {
    CHECK(has(highlight("+added\n-gone\n ctx", "diff"), "<span class=\"tok-add\">+added</span>"));
    CHECK(has(highlight("+added\n-gone\n ctx", "diff"), "<span class=\"tok-del\">-gone</span>"));
    CHECK(has(highlight("@@ -1 +1 @@", "patch"),        "<span class=\"tok-com\">@@ -1 +1 @@</span>"));
}

TEST(a_language_it_does_not_know_is_still_escaped) {
    CHECK_EQ(js().eval(highlight("<b>&</b>", "brainfuck")), "&lt;b&gt;&amp;&lt;/b&gt;");
    CHECK_EQ(js().eval(highlight("a < b", "")), "a &lt; b");
}

TEST(the_aliases_a_model_actually_writes) {
    for (const char* lang : {"c++", "cxx", "hpp", "cc"}) {
        CHECK(has(highlight("const x", lang), "tok-key"));
    }
    for (const char* lang : {"py", "python3"}) {
        CHECK(has(highlight("def f", lang), "tok-key"));
    }
    CHECK(has(highlight("fn main", "rs"), "tok-key"));
    CHECK(has(highlight("func main", "golang"), "tok-key"));
}

TEST(html_is_colored_as_tags_attributes_and_the_code_inside_it) {
    const std::string page = "<p class=\"a\" hidden>Tom &amp; Jerry</p><!-- note -->"
                             "<style>.a { color: red; }</style><script>const x = 1;</script>";
    CHECK(has(highlight(page, "html"), "<span class=\"tok-key\">p</span>"));
    CHECK(has(highlight(page, "html"), "<span class=\"tok-typ\">class</span>"));
    CHECK(has(highlight(page, "html"), "<span class=\"tok-str\">&quot;a&quot;</span>"));
    CHECK(has(highlight(page, "html"), "<span class=\"tok-num\">&amp;amp;</span>"));
    CHECK(has(highlight(page, "html"), "<span class=\"tok-com\">&lt;!-- note --&gt;</span>"));
    // What a style and a script hold, as CSS and as JavaScript.
    CHECK(has(highlight(page, "html"), "<span class=\"tok-typ\">color</span>"));
    CHECK(has(highlight(page, "html"), "<span class=\"tok-key\">const</span>"));
    // A value with no quotes is a value, and a less-than is not a tag.
    CHECK(has(highlight("<a href=x>", "htm"), "<span class=\"tok-str\">x</span>"));
    CHECK(!has(highlight("a < b", "html"), "tok-key"));
    CHECK(has(highlight("<?xml version=\"1.0\"?>", "xml"), "<span class=\"tok-typ\">version</span>"));
}

TEST(css_is_colored_by_selector_property_and_value) {
    const std::string css = ".card:hover { margin: 0 -2px 1.5rem; color: #FF8700 !important; }";
    CHECK(has(highlight(css, "css"), "<span class=\"tok-key\">card</span>"));
    CHECK(has(highlight(css, "css"), "<span class=\"tok-typ\">margin</span>"));
    CHECK(has(highlight(css, "css"), "<span class=\"tok-num\">1.5rem</span>"));
    CHECK(has(highlight(css, "css"), "<span class=\"tok-num\">#FF8700</span>"));
    CHECK(has(highlight(css, "scss"), "<span class=\"tok-key\">!important</span>"));
    CHECK(has(highlight("@media (x: 1px) {}", "css"), "<span class=\"tok-key\">@media</span>"));
}

TEST(markdown_colors_its_headings_and_the_code_in_its_fences) {
    const std::string md = "# Title\n\nSee `x` and [docs](https://d.test).\n\n- one\n\n```js\nconst a = 1;\n```";
    CHECK(has(highlight(md, "md"), "<span class=\"tok-key\"># Title</span>"));
    CHECK(has(highlight(md, "md"), "<span class=\"tok-str\">`x`</span>"));
    CHECK(has(highlight(md, "md"), "<span class=\"tok-str\">https://d.test</span>"));
    CHECK(has(highlight(md, "md"), "<span class=\"tok-num\">-</span>"));
    CHECK(has(highlight(md, "markdown"), "<span class=\"tok-key\">const</span>"));
}

TEST(the_languages_a_project_is_built_from_are_all_colored) {
    CHECK(has(highlight("FROM node:20\nRUN echo $HOME", "dockerfile"), "<span class=\"tok-key\">FROM</span>"));
    CHECK(has(highlight("all: $(OBJ)\n\t$(CC) -o $@", "makefile"), "<span class=\"tok-var\">$(CC)</span>"));
    CHECK(has(highlight("set X=1\necho %X%", "bat"), "<span class=\"tok-var\">%X%</span>"));
    CHECK(has(highlight("REM a note", "cmd"), "<span class=\"tok-com\">REM a note</span>"));
    CHECK(has(highlight("function F { param($a) }", "ps1"), "<span class=\"tok-var\">$a</span>"));
    CHECK(has(highlight("<# block #>", "powershell"), "<span class=\"tok-com\">&lt;# block #&gt;</span>"));
    CHECK(has(highlight("public record P(int X);", "cs"), "<span class=\"tok-key\">record</span>"));
    CHECK(has(highlight("guard let x else { return }", "swift"), "<span class=\"tok-key\">guard</span>"));
    CHECK(has(highlight("suspend fun f() {}", "kt"), "<span class=\"tok-key\">suspend</span>"));
    CHECK(has(highlight("defmodule A do end", "ex"), "<span class=\"tok-key\">defmodule</span>"));
    CHECK(has(highlight("{- c -} main = do", "hs"), "<span class=\"tok-com\">{- c -}</span>"));
    CHECK(has(highlight("resource \"a\" \"b\" {}", "tf"), "<span class=\"tok-key\">resource</span>"));
    CHECK(has(highlight("message A { string b = 1; }", "proto"), "<span class=\"tok-typ\">string</span>"));
    CHECK(has(highlight("query { a }", "graphql"), "<span class=\"tok-key\">query</span>"));
    CHECK(has(highlight("type T = keyof U", "ts"), "<span class=\"tok-key\">keyof</span>"));
    CHECK(has(highlight("\\section{A}", "tex"), "<span class=\"tok-key\">\\section</span>"));
    CHECK(has(highlight("node_modules/ # deps", "gitignore"), "<span class=\"tok-com\"># deps</span>"));
}

TEST(a_file_is_read_as_the_language_its_name_says) {
    const auto lang = [](const std::string& path) { return js().eval("languageOf(" + lit(path) + ")"); };
    CHECK_EQ(lang("src/app.py"), std::string("py"));
    CHECK_EQ(lang("Dockerfile"), std::string("dockerfile"));
    CHECK_EQ(lang("build/Makefile"), std::string("makefile"));
    CHECK_EQ(lang("CMakeLists.txt"), std::string("cmake"));
    CHECK_EQ(lang("a\\b\\.gitignore"), std::string("gitignore"));
    CHECK_EQ(lang(".env.local"), std::string("shell"));
    CHECK_EQ(lang("README"), std::string(""));
    // And a block whose fence did not say, that is plainly a page.
    CHECK_EQ(js().eval("guessLanguage(['<!DOCTYPE html>', '<html>'])"), std::string("html"));
}

TEST(coloring_never_loses_or_invents_text) {
    // The one property that matters: strip the spans and the code must be
    // exactly what went in. A lexer that drops a character silently
    // corrupts what the model wrote.
    const std::vector<std::pair<std::string, std::string>> samples = {
        {"cpp",  "auto f = [&](int n) { /* x */ return \"a\" + n; }; // end"},
        {"py",   "def g():\n    \"\"\"d\"\"\"\n    return {1: 'x'}  # t"},
        {"sh",   "for f in *.txt; do echo \"${f}\" $HOME; done # loop"},
        {"rs",   "fn main() { let s: &str = \"hi\"; }"},
        {"sql",  "SELECT a FROM t WHERE b = 'q' -- note"},
        {"json", "{\"k\": [1, 2.5, null]}"},
        {"",     "plain text & nothing"},
        {"cpp",  "\"unterminated"},
        {"cpp",  "/* unterminated"},
        {"py",   "'''unterminated"},
        {"cpp",  ""},
        {"html", "<!DOCTYPE html>\n<p class=a id=\"b\">Tom &amp; <b>x</b></p><!-- c -->\n"
                 "<style>.a { color: #fff; margin: 0 -2px; }</style><script>if (a < b) {}</script>"},
        {"html", "<div class=\"unterminated"},
        {"html", "a < b && c > d <"},
        {"svg",  "<svg viewBox=\"0 0 1 1\"><path d=\"M0 0\"/></svg>"},
        {"css",  ".a:hover, #b > c { font: 12px/1.5 \"Inter\", sans-serif !important; } @media (x: 1px) {}"},
        {"md",   "# T\n\n- `a` and [b](c \"d\")\n\n```py\ndef f(): pass\n```\n> q"},
        {"md",   "```\nunterminated"},
        {"dockerfile", "FROM a:1\nRUN echo $HOME ${X} # c"},
        {"makefile", "all: $(OBJ)\n\t$(CC) $@ $^ # c"},
        {"bat",  "@echo off\nREM c\nset X=%1 %X% %~dp0 %"},
        {"ps1",  "function F { param($a) } <# b #> # c"},
        {"tex",  "\\section{A} 50\\% % c"},
    };
    for (const auto& [lang, text] : samples) {
        const std::string expression =
            "(function(){const h=" + highlight(text, lang) + ";"
            "return h.replace(/<[^>]*>/g,'')"
            ".replace(/&lt;/g,String.fromCharCode(60))"
            ".replace(/&gt;/g,String.fromCharCode(62))"
            ".replace(/&quot;/g,String.fromCharCode(34))"
            ".replace(/&#39;/g,String.fromCharCode(39))"
            // &amp; last, or text that was already an entity unescapes twice.
            ".replace(/&amp;/g,String.fromCharCode(38));})()";
        CHECK_EQ(js().eval(expression), text);
    }
}

// --- a file an expert wants to write ----------------------------------
//
// The one screen where the two answers are not interchangeable, so what it
// shows has to be right: which file, whether it exists, and what would be in
// it afterwards.

TEST(a_new_file_is_shown_whole_and_marked_as_an_addition) {
    const std::string call =
        "pendingEdit({path:'src/hello.py', before:'', after:'print(1)\\nprint(2)'})";
    CHECK(has(call, "New file"));
    CHECK(has(call, "src/hello.py"));
    // The language comes from the extension, since nothing else says.
    CHECK(has(call, "<span class=\"lang\">python</span>"));
    CHECK(has(call, "code-add"));
    // Both of its lines, whole.
    CHECK_EQ(js().eval(call + ".split('print(').length - 1"), "2");
    CHECK(has(call, "id=\"edit-yes\""));
    CHECK(has(call, "id=\"edit-no\""));
}

TEST(a_change_to_a_file_is_shown_as_the_lines_that_move) {
    const std::string call =
        "pendingEdit({path:'a.py', before:'one\\ntwo', after:'one\\nthree'})";
    CHECK(has(call, "Edit"));
    CHECK_EQ(js().eval(call + ".includes('New file')"), "false");
    // The rest of the file is not what is being decided, so it is not shown
    // whole: one line leaves and one arrives.
    CHECK(has(call, "dl-del"));
    CHECK(has(call, "dl-add"));
    CHECK(has(call, "+1"));
}

TEST(an_edit_that_would_write_nothing_says_so) {
    // An empty code block reporting "1 line" reads as the interface being
    // broken rather than the request being odd.
    CHECK(has("pendingEdit({path:'a.py', before:'', after:''})", "an empty file"));
    CHECK(has("pendingEdit({path:'a.py', before:'x', after:'  '})",
              "this would empty the file"));
    CHECK_EQ(js().eval("pendingEdit({path:'a.py', before:'', after:''}).includes('1 line')"),
             "false");
}

TEST(a_path_from_a_model_is_escaped_like_everything_else) {
    CHECK(has("pendingEdit({path:'<b>x</b>', before:'', after:'y'})", "&lt;b&gt;"));
}

// --- diffs ------------------------------------------------------------
//
// Carried over from tests/test_code_lines.cpp.

TEST(an_unchanged_file_is_all_context) {
    CHECK_EQ(js().eval("diffLines('a\\nb', 'a\\nb').every(l => l.kind === 'same')"), "true");
    CHECK_EQ(js().eval("diffLines('a\\nb', 'a\\nb').length"), "2");
}

TEST(an_added_line_is_marked_and_only_it) {
    CHECK_EQ(js().eval("diffLines('a\\nc', 'a\\nb\\nc')"
                    ".filter(l => l.kind === 'add').map(l => l.text).join()"), "b");
    CHECK_EQ(js().eval("diffLines('a\\nc', 'a\\nb\\nc')"
                    ".filter(l => l.kind === 'del').length"), "0");
}

TEST(a_removed_line_is_marked_and_only_it) {
    CHECK_EQ(js().eval("diffLines('a\\nb\\nc', 'a\\nc')"
                    ".filter(l => l.kind === 'del').map(l => l.text).join()"), "b");
}

TEST(a_changed_line_is_a_removal_and_an_addition) {
    CHECK_EQ(js().eval("diffLines('a\\nold\\nc', 'a\\nnew\\nc')"
                       ".filter(l => l.kind !== 'same')"
                       ".map(l => l.kind + ':' + l.text).join()"),
             "del:old,add:new");
}

TEST(a_new_file_is_all_additions) {
    CHECK_EQ(js().eval("diffLines('', 'a\\nb').filter(l => l.kind === 'add').length"), "2");
}

TEST(the_diff_keeps_every_line_of_both_texts) {
    // Reading the kept and removed lines back gives the first file; the
    // kept and added lines give the second. Anything else means the view
    // is showing a file that does not exist.
    const char* expression =
        "(function(){const d=diffLines('a\\nb\\nc\\nd', 'a\\nx\\nc\\ny\\nz');"
        "const before=d.filter(l=>l.kind!=='add').map(l=>l.text).join('\\n');"
        "const after=d.filter(l=>l.kind!=='del').map(l=>l.text).join('\\n');"
        "return (before==='a\\nb\\nc\\nd') + ',' + (after==='a\\nx\\nc\\ny\\nz');})()";
    CHECK_EQ(js().eval(expression), "true,true");
}

TEST(a_file_too_large_to_diff_says_so_instead_of_hanging) {
    CHECK_EQ(js().eval("diffLines(Array(3000).fill('x').join('\\n'), "
                    "Array(3000).fill('y').join('\\n'))[0].kind"), "note");
}

// --- the panes ------------------------------------------------------------
//
// The code, source and preview panes beside the conversation, with a project
// open: a tree, a file, what git says, a page with an element picked. Set up
// over the busy state.

const char* const kPaneState = R"JS(
state.tree = { root: '~/demo', cut: false, entries: [
  { path: 'src', name: 'src', dir: true, depth: 0, bytes: 0 },
  { path: 'src/todo.py', name: 'todo.py', dir: false, depth: 1, bytes: 120 } ] };
state.open.file = { path: 'src/todo.py', content: 'print(1)\n', language: 'py', bytes: 120, cut: false };
state.source = { git: true, repo: true, branch: 'main', remote: '', ahead: 0, behind: 0, gh: true,
  changes: [{ path: 'src/todo.py', status: 'M', staged: false }] };
state.log = [{ hash: 'abc1234', subject: 'First', author: 'Me', when: '2 hours ago' }];
state.diff = '--- a/x\n+++ b/x\n@@ -1 +1 @@\n-a\n+b\n';
state.open.diff = 'src/todo.py';
state.preview = { pages: ['index.html'], page: 'index.html', url: '', html: '<html><body><h1 id="t">Hi</h1></body></html>',
  inlined: ['site.css'], skipped: [], picking: true, loading: false, error: '',
  picked: { selector: '#t', tag: 'h1', text: 'Hi', styles: { padding: '8px', color: 'rgb(255, 135, 0)' }, box: { w: 100, h: 40 } },
  changes: [{ selector: '#t', prop: 'padding', value: '12px' }] };
state.processes = [{ name: 'p1', command: 'npm run dev', running: true, status: -1, seconds: 42 }];
'ok';
)JS";

TEST(a_turn_from_before_that_became_a_build_is_drawn_as_what_it_left) {
    // A conversation from when a message could become a build: its turn is
    // the message and what the build left, drawn as any turn is.
    const std::string chat = page().eval(
        "(function () { var turns = state.snapshot.turns;"
        " state.snapshot.turns = [{ prompt: 'a calculator', reply: 'It is built.\\n\\nFiles changed: calc.html',"
        "   build: 'old1', rev: 50, streaming: false, failed: false, canceled: false }];"
        " turnCache.clear(); var out = views.chat(); state.snapshot.turns = turns; turnCache.clear();"
        " return out; })()");
    CHECK(chat.find("a calculator") != std::string::npos);
    CHECK(chat.find("Files changed: calc.html") != std::string::npos);
    CHECK(chat.find("build-old1") == std::string::npos);
}

TEST(a_scratch_folder_shows_its_panes_once_it_has_files) {
    // A chat with no project has its own folder: nothing to show beside the
    // conversation until a turn has put something in it.
    const std::string shown = page().eval(
        "(function () { var p = state.snapshot.project, tree = state.tree;"
        " state.snapshot.project = { open: true, scratchpad: true, root: '/s/1', name: 'Scratchpad' };"
        " state.tree = { entries: [] }; state.chatPane = 'code';"
        " var empty = [folderShown(), shownPane(), paneNav() === ''].join(',');"
        " state.tree = { entries: [{ path: 'index.html', name: 'index.html', dir: false, depth: 0, bytes: 9 }] };"
        " var full = [folderShown(), shownPane(), paneNav() !== ''].join(',');"
        " state.snapshot.project = p; state.tree = tree; state.chatPane = 'chat';"
        " return empty + '|' + full; })()");
    CHECK_EQ(shown, std::string("false,chat,true|true,code,true"));
    // On another pane, the conversation's tab says when it wants somebody:
    // an edit waiting.
    const std::string marked = page().eval(
        "(function () { var e = state.snapshot.pending_edit, tree = state.tree;"
        " state.tree = { entries: [{ path: 'a.py', name: 'a.py', dir: false, depth: 0, bytes: 1 }] };"
        " state.snapshot.pending_edit = { path: 'a.py', before: '', after: 'x' }; state.chatPane = 'code';"
        " var waiting = paneNav(); state.snapshot.pending_edit = null; var quiet = paneNav();"
        " state.chatPane = 'chat'; state.snapshot.pending_edit = { path: 'a.py', before: '', after: 'x' };"
        " var here = paneNav(); state.snapshot.pending_edit = e; state.tree = tree;"
        " return [waiting, quiet, here].join('|'); })()");
    const std::size_t first = marked.find('|');
    const std::size_t second = marked.find('|', first + 1);
    CHECK(marked.substr(0, first).find(">Chat<span class=\"pip\">") != std::string::npos);
    CHECK(marked.substr(first + 1, second - first - 1).find("pip") == std::string::npos);
    CHECK(marked.substr(second + 1).find("pip") == std::string::npos);
}

TEST(the_shelf_starts_collapsed_and_says_nothing_when_it_has_nothing) {
    CHECK_EQ(page().eval(kPaneState), "ok");
    // Collapsed: nothing of it on screen. The top bar has the way to open it.
    const std::string shut = page().eval("(state.chatPane = 'chat', views.chat())");
    CHECK(shut.find("shelf") == std::string::npos);
    CHECK(page().eval("topView()").find("data-act=\"shelf-toggle\"") != std::string::npos);
    CHECK(shut.find("class=\"pane-nav\"") == std::string::npos);
    CHECK(shut.find("id=\"transcript\"") != std::string::npos);
    // Open on a folder: its panes, and the conversation and the box still there.
    for (const char* pane : {"code", "source", "preview"}) {
        const std::string chat = page().eval(std::string("(state.chatPane = '") + pane + "', views.chat())");
        CHECK(chat.find("id=\"transcript\"") != std::string::npos);
        CHECK(chat.find("id=\"prompt\"") != std::string::npos);
        CHECK(chat.find("id=\"pane-body\"") != std::string::npos);
        CHECK(chat.find("class=\"split open\"") != std::string::npos);
        CHECK(chat.find("<section class=\"shelf\"") != std::string::npos);
        CHECK(chat.find("id=\"splitter-shelf\"") != std::string::npos);
        CHECK(chat.find(">Nothing<") == std::string::npos);
    }
    // Open on nothing: the one word, with no build to go through to more of it.
    const char* const empty =
        "(function (project, tree) { var p = state.snapshot.project, t = state.tree, s = state.shelf;"
        " state.snapshot.project = project; state.tree = tree; state.chatPane = 'code';"
        " state.shelf = { build: null, items: [] };"
        " var out = views.chat(); state.snapshot.project = p; state.tree = t; state.shelf = s;"
        " state.chatPane = 'chat'; return out; })";
    for (const char* const args : {"({ open: false }, null)",
                                   "({ open: true, scratchpad: true, root: '/s/1' }, { entries: [] })",
                                   "({ open: true, root: '/work/empty' }, { entries: [] })"}) {
        const std::string nothing = page().eval(std::string(empty) + args);
        CHECK(nothing.find("<div class=\"shelf-empty\">Nothing</div>") != std::string::npos);
        CHECK(nothing.find("data-pane=\"code\"") == std::string::npos);
        CHECK(nothing.find("id=\"pane-body\"") == std::string::npos);
    }
    // The same button opens it on its list, and collapses it; the build's
    // last tab is kept for when the build is entered again.
    const std::string toggled = page().eval(
        "(function () { var view = state.view, tab = state.shelfTab, enter = enterPane; enterPane = function () {};"
        " state.view = 'chat'; state.chatPane = 'chat'; state.shelfTab = 'preview';"
        " actions['shelf-toggle'](); var a = state.chatPane; actions['shelf-toggle'](); var b = state.chatPane;"
        " var kept = state.shelfTab;"
        " enterPane = enter; state.view = view; state.shelfTab = tab; return a + ',' + b + ',' + kept; })()");
    CHECK_EQ(toggled, std::string("shelf,chat,preview"));
    // Another conversation starts with it collapsed. A chat getting its
    // first id is the same conversation, and leaves it open.
    const std::string conversations = page().eval(
        "(function () { var s = state.snapshot.session, jobs = function () { onSnapshot.forEach(function (j) { j(); }); };"
        " state.snapshot.session = 'a'; jobs(); state.chatPane = 'code';"
        " state.snapshot.session = 'b'; jobs(); var other = state.chatPane;"
        " state.snapshot.session = ''; jobs(); state.chatPane = 'code';"
        " state.snapshot.session = 'c'; jobs(); var first = state.chatPane;"
        " state.snapshot.session = s; jobs(); state.chatPane = 'chat'; return other + ',' + first; })()");
    CHECK_EQ(conversations, std::string("chat,code"));
}

TEST(the_side_menus_collapse_entirely_and_are_only_in_the_chat) {
    CHECK_EQ(page().eval(kPaneState), "ok");
    // Both collapsed: the conversation, and no strip of either at its sides.
    const std::string folded = page().eval(
        "(function () { var w = state.sidebar, p = state.chatPane; state.sidebar = 0; state.chatPane = 'chat';"
        " var out = views.chat(); state.sidebar = w; state.chatPane = p; return out; })()");
    CHECK(folded.find("<aside") == std::string::npos);
    CHECK(folded.find("id=\"splitter\"") == std::string::npos);
    CHECK(folded.find("shelf") == std::string::npos);
    CHECK(folded.find("id=\"transcript\"") != std::string::npos);

    // Every other view has neither, however they were left, and the top bar
    // keeps both buttons' places so that its tabs do not move.
    for (const char* view : {"create", "models", "bench", "history", "settings"}) {
        const std::string set = std::string("(function () { var v = state.view, p = state.chatPane, w = state.sidebar;"
                                            " state.view = '") + view + "'; state.chatPane = 'code'; state.sidebar = 15;";
        const std::string there = page().eval(set + " var out = views." + view + "();"
                                              " state.view = v; state.chatPane = p; state.sidebar = w; return out; })()");
        CHECK(there.find("<aside") == std::string::npos);
        CHECK(there.find("id=\"side\"") == std::string::npos);
        CHECK(there.find("<section class=\"shelf\"") == std::string::npos);
        const std::string top = page().eval(set + " var out = topView();"
                                            " state.view = v; state.chatPane = p; state.sidebar = w; return out; })()");
        CHECK(top.find("class=\"icon unseen\" data-act=\"fold\"") != std::string::npos);
        CHECK(top.find("class=\"icon unseen\" data-act=\"shelf-toggle\"") != std::string::npos);
    }

    // What the program last said is in the top bar, in every view.
    const char* const said =
        "(function (view, w) { var v = state.view, e = state.error, was = state.sidebar;"
        " state.view = view; state.sidebar = w; state.error = 'it failed'; var out = topView();"
        " state.view = v; state.error = e; state.sidebar = was; return out; })";
    CHECK(page().eval(std::string(said) + "('models', 15)")
              .find("class=\"top-status bad\" title=\"it failed\"><span class=\"top-text\">it failed<")
          != std::string::npos);
    CHECK(page().eval(std::string(said) + "('chat', 0)").find(">it failed<") != std::string::npos);
    // With the side menu open too: it no longer keeps a line of its own for
    // this, which left an empty row above the delegator most of the time.
    CHECK(page().eval(std::string(said) + "('chat', 15)").find(">it failed<") != std::string::npos);
    CHECK(page().eval("sideView()").find("side-status") == std::string::npos);
    // Eject is a button of the menu's like the others in it.
    CHECK(page().eval("sideView()").find("class=\"action wide\" data-act=\"eject\"") != std::string::npos);
}

TEST(a_push_that_changes_nothing_on_the_shelf_leaves_it) {
    CHECK_EQ(page().eval(kPaneState), "ok");
    const std::string made = page().eval(
        "(function () { var n = 0, code = codePane, queued = drawQueued; codePane = function () { n++; return code(); };"
        " state.chatPane = 'code'; var seen = [];"
        " render(); views.chat(); seen.push(n);"
        " drawQueued = false; renderPush(true); views.chat(); seen.push(n);"
        " drawQueued = false; renderPush(false); views.chat(); seen.push(n);"
        // Asked for by something else as well, it is made again.
        " render(); renderPush(true); views.chat(); seen.push(n);"
        " codePane = code; shelfKept = false; drawQueued = queued; state.chatPane = 'chat'; return seen.join(','); })()");
    CHECK_EQ(made, std::string("1,1,2,3"));
    // What it draws from, and nothing else, makes a push count.
    const std::string inputs = page().eval(
        "(function () { var a = { busy: false, project: { root: '/p', open: true }, turns: [1] };"
        " var b = { busy: false, project: { root: '/p', open: true }, turns: [1, 2], status: 'x' };"
        " var c = { busy: true, project: { root: '/p', open: true } };"
        " return [shelfInputs(a) === shelfInputs(b), shelfInputs(a) === shelfInputs(c)].join(','); })()");
    CHECK_EQ(inputs, std::string("true,false"));
}

TEST(the_first_thing_a_prompt_makes_opens_the_shelf_on_its_list) {
    CHECK_EQ(page().eval(kPaneState), "ok");
    const std::string got = page().eval(
        "(function () { var seen = [], load = loadShelf, turns = state.snapshot.turns, view = state.view,"
        " busy = state.snapshot.busy, rev = state.snapshot.shelf_rev;"
        " loadShelf = function () {};"
        " state.view = 'chat'; state.chatPane = 'chat'; state.snapshot.busy = true; state.snapshot.shelf_rev = 1;"
        " var jobs = function () { onSnapshot.forEach(function (job) { job(); }); }; jobs();"
        " var ask = function (made, shut) {"
        "   var turn = { prompt: 'x', reply: '', streaming: true, actions: [] };"
        "   state.snapshot.turns = state.snapshot.turns.concat([turn]); jobs();"
        "   for (var i = 0; i < made; i += 1) { state.snapshot.shelf_rev += 1; jobs();"
        "     if (shut && shownPane() !== 'chat') setPane('chat'); }"
        "   var here = state.chatPane; state.chatPane = 'chat'; seen.push('[' + here + ']'); };"
        " ask(0);"        // nothing made, nothing opened
        " ask(2);"        // on its list, once, not into the build
        " ask(1, true);"  // shut, it stays shut for that prompt
        " ask(1);"        // and the next prompt opens it again
        " loadShelf = load; state.snapshot.turns = turns; state.view = view; state.snapshot.busy = busy;"
        " state.snapshot.shelf_rev = rev; state.chatPane = 'chat'; jobs(); return seen.join(' '); })()");
    CHECK_EQ(got, std::string("[chat] [shelf] [chat] [shelf]"));
}

TEST(the_shelf_lists_the_build_and_each_thing_to_download) {
    const char* const drawn_with =
        "(function (listing, saved) { var s = state.shelf, k = state.shelfSaved, p = state.chatPane;"
        " state.shelf = listing; state.shelfSaved = saved; state.chatPane = 'shelf';"
        " var out = views.chat(); state.shelf = s; state.shelfSaved = k; state.chatPane = p; return out; })";
    const std::string shelf = page().eval(std::string(drawn_with) +
        "({ root: '~/.crucible/Scratchpad/1', build: { name: 'Budget', files: 3, updated: 1, project: false, page: 'index.html' },"
        "   items: [{ path: 'out/report.pdf', name: 'report.pdf', kind: 'pdf', bytes: 2048, added: 1 }] },"
        " { path: 'out/report.pdf', to: '~/Downloads/report.pdf' })");
    CHECK(shelf.find(">Build<") != std::string::npos);
    CHECK(shelf.find(">Budget<") != std::string::npos);
    CHECK(shelf.find("data-act=\"build-enter\">Enter build<") != std::string::npos);
    CHECK(shelf.find("data-act=\"build-remove\"") != std::string::npos);
    CHECK(shelf.find(">PDF<") != std::string::npos);
    CHECK(shelf.find("data-act=\"shelf-download\" data-path=\"out/report.pdf\"") != std::string::npos);
    CHECK(shelf.find("data-act=\"shelf-delete\"") != std::string::npos);
    CHECK(shelf.find("Saved to ~/Downloads/report.pdf") != std::string::npos);
    // A project's build is entered, never deleted from here.
    const std::string project = page().eval(std::string(drawn_with) +
        "({ root: '~/work', build: { name: 'work', files: 0, updated: 0, project: true }, items: [] }, null)");
    CHECK(project.find("Enter build") != std::string::npos);
    CHECK(project.find("build-remove") == std::string::npos);
    // Entered, the build has its tabs and the way back.
    const std::string entered = page().eval(
        "(function () { var p = state.chatPane; state.chatPane = 'code'; var out = views.chat(); state.chatPane = p; return out; })()");
    CHECK(entered.find("data-act=\"back-to-shelf\">Back to shelf<") != std::string::npos);
    CHECK(entered.find("class=\"action small back\"") != std::string::npos);
    CHECK(entered.find("data-pane=\"code\"") != std::string::npos);
}

TEST(each_thing_on_the_shelf_is_viewed_on_the_shelf_as_what_it_is) {
    // The viewer as it draws `viewer`, which is state.viewer for the call.
    const char* const with =
        "(function (viewer) { var v = state.viewer, p = state.chatPane; state.viewer = viewer; state.chatPane = 'view';"
        " var out = views.chat(); state.viewer = v; state.chatPane = p; return out; })";
    const auto view = [&with](const std::string& viewer) { return page().eval(std::string(with) + "(" + viewer + ")"); };
    const auto sound = [&with](const std::string& viewer) { return drawn(std::string(with) + "(" + viewer + ")"); };

    // A PDF, in the window's own reader, and read as its words.
    const std::string pdf = "{ path: 'out/report.pdf', name: 'report.pdf', kind: 'pdf', show: 'pdf', bytes: 9,"
                            " mime: 'application/pdf', url: 'blob:null/1', mode: 'page', loading: false }";
    const std::string page_of = view(pdf);
    CHECK(page_of.find("<iframe class=\"viewer-frame\" src=\"blob:null/1\"") != std::string::npos);
    CHECK(page_of.find("data-act=\"back-to-shelf\"") != std::string::npos);
    CHECK(page_of.find("data-mode=\"text\"") != std::string::npos);
    CHECK(page_of.find("data-act=\"shelf-download\" data-path=\"out/report.pdf\"") != std::string::npos);
    CHECK_EQ(sound(pdf), std::string("ok"));
    const std::string words = view("{ path: 'a.pdf', name: 'a.pdf', show: 'pdf', url: 'blob:x', mode: 'text',"
                                   " words: 'Total <b>9</b>', wordsCut: true, loading: false }");
    CHECK(words.find("Total &lt;b&gt;9&lt;/b&gt;") != std::string::npos);
    CHECK(words.find("Only the start of it is shown") != std::string::npos);
    CHECK(words.find("<iframe") == std::string::npos);

    // Markdown set, a table as one, pictures and players from their blobs.
    CHECK(view("{ path: 'n.md', name: 'n.md', show: 'text', language: 'md', text: '# Plan\\n\\nTwo *words*.' }")
              .find("<h1") != std::string::npos);
    const std::string table = view("{ path: 't.csv', name: 't.csv', show: 'text', language: 'csv',"
                                   " text: 'name,note\\nA,\"says \"\"<hi>\"\", twice\"\\nB,2\\n' }");
    CHECK(table.find("<th>name</th><th>note</th>") != std::string::npos);
    CHECK(table.find("<td>says &quot;&lt;hi&gt;&quot;, twice</td>") != std::string::npos);
    CHECK(view("{ path: 'p.png', name: 'p.png', show: 'image', url: 'blob:p' }").find("<img src=\"blob:p\"")
          != std::string::npos);
    CHECK(view("{ path: 'v.mp4', name: 'v.mp4', show: 'video', url: 'blob:v' }").find("<video controls src=\"blob:v\"")
          != std::string::npos);

    // What is in an archive, and that there is more of it.
    const std::string archive = view("{ path: 'a.zip', name: 'a.zip', show: 'archive', count: 5,"
                                     " entries: [{ name: 'src/<x>.js', bytes: 10 }, { name: 'b', bytes: 2048 }] }");
    CHECK(archive.find("src/&lt;x&gt;.js") != std::string::npos);
    CHECK(archive.find("2.0 KB") != std::string::npos);
    CHECK(archive.find("and 3 more files") != std::string::npos);

    // On its way, and nothing to show.
    CHECK(view("{ path: 'v.mp4', name: 'v.mp4', loading: true, got: 50, bytes: 100 }").find("Reading... 50%")
          != std::string::npos);
    CHECK(view("{ path: 'b.bin', name: 'b.bin', kind: 'file', show: 'none', bytes: 3 }").find("Nothing to show here")
          != std::string::npos);
    CHECK_EQ(sound("{ path: 'b.bin', name: 'b.bin', kind: 'file', show: 'none', bytes: 3 }"), std::string("ok"));

    // A viewer put away is the list.
    CHECK_EQ(page().eval("(function () { var v = state.viewer, p = state.chatPane; state.viewer = null;"
                         " state.chatPane = 'view'; var out = shownPane(); state.viewer = v; state.chatPane = p;"
                         " return out; })()"),
             std::string("shelf"));
    // The build's card keeps it as one archive.
    CHECK(page().eval("(function () { var s = state.shelf, p = state.chatPane; state.chatPane = 'shelf';"
                      " state.shelf = { build: { name: 'Budget', files: 2, updated: 1, project: false }, items: [] };"
                      " var out = views.chat(); state.shelf = s; state.chatPane = p; return out; })()")
              .find("data-act=\"shelf-download\" data-path=\"/build\"") != std::string::npos);
}

TEST(a_reply_sent_as_what_it_adds_is_put_back_together) {
    const std::string got = page().eval(
        "(function () { var kept = Array.from(turnsByRev.values());"
        " keepTurns([{ rev: 5, prompt: 'p', reply: 'Here', reasoning: 'Plan', streaming: true,"
        "   route: { expert: 'x' }, actions: [{ summary: 'wrote a' }] }]);"
        " var one = resolveTurns([{ rev: 6, from: 5, reply_add: ' it is', reasoning_add: ', done', streaming: true,"
        "   output_tokens: 4, route: { expert: 'x' } }])[0];"
        " keepTurns([one]);"
        " var two = resolveTurns([{ rev: 7, from: 6, streaming: false, actions_from: 1,"
        "   actions: [{ summary: 'ran b' }] }])[0];"
        " var lost = resolveTurns([{ rev: 9, from: 8, reply_add: 'x' }]);"
        " keepTurns(kept);"
        " return [one.prompt, one.reply, one.reasoning, one.output_tokens, one.actions.length, 'from' in one,"
        "   two.reply, two.actions.map(function (a) { return a.summary; }).join('+'), 'route' in two, two.streaming,"
        "   lost].join('|'); })()");
    CHECK_EQ(got, std::string("p|Here it is|Plan, done|4|1|false|Here it is|wrote a+ran b|false|false|"));
}

TEST(a_turn_of_hundreds_of_actions_is_made_once_and_drawn_from_then_on) {
    // More actions than the page keeps the markup of, drawn again for every
    // push: what a draw asked for stays made, and what it did not goes once
    // there is too much. Emptied whole instead, nearly every action was made
    // again for every push.
    CHECK_EQ(page().eval(R"JS((function () {
      var acts = [];
      for (var i = 0; i < 450; i += 1) acts.push({ summary: 'ran step ' + i, body: 'printed ' + i });
      var draw = function (list) { list.forEach(function (a) { actionView(a); }); keepActionsAsked(); };
      actionsMade.clear();
      draw(acts);
      var made = actionSerial;
      draw(acts);
      var again = actionSerial - made;
      // A draw of another view lets none go; one that asks for one lets the rest go.
      keepActionsAsked();
      var kept = actionsMade.size;
      draw([acts[7]]);
      var left = actionsMade.size;
      actionsMade.clear();
      return [again, kept, left].join(','); })())JS"), std::string("0,450,1"));
}

TEST(the_terminal_plays_what_a_program_prints_as_a_terminal_would) {
    // A screen `cols` by `rows`, fed each of `pieces` in turn: what is on it.
    const auto played = [](int cols, int rows, const std::string& pieces) {
        return page().eval("(function () { var said = []; var s = termScreen(" + std::to_string(cols) + ", "
                           + std::to_string(rows) + ", function (r) { said.push(r); });"
                           " [" + pieces + "].forEach(function (p) { s.feed(p); });"
                           " return s.text().replace(/\\n+$/, '') + (said.length ? '|' + JSON.stringify(said) : ''); })()");
    };
    // Lines, a carriage return over what was there, erasing to the end.
    CHECK_EQ(played(20, 4, "'hello\\r\\nworld'"), std::string("hello\nworld"));
    CHECK_EQ(played(20, 4, "'abcdef\\x1b[3D\\x1b[K'"), std::string("abc"));
    CHECK_EQ(played(20, 4, "'12345\\rab'"), std::string("ab345"));
    // A long line wraps, and a full screen scrolls, the top line kept above.
    CHECK_EQ(played(5, 3, "'abcdefg'"), std::string("abcde\nfg"));
    CHECK_EQ(played(5, 3, "'a\\r\\nb\\r\\nc\\r\\nd'"), std::string("b\nc\nd"));
    CHECK_EQ(page().eval("(function () { var s = termScreen(5, 2, function () {}); s.feed('one\\r\\ntwo\\r\\nthree');"
                         " return s.gone().lines.map(function (l) { return l.ch.join('').trim(); }).join(','); })()"),
             std::string("one"));
    // Moved to, written over, and across a sequence split between reads.
    CHECK_EQ(played(10, 3, "'\\x1b[2;4HX', '\\x1b[1', ';1HY'"), std::string("Y\n   X"));
    // The other screen, and back to the first as it was.
    CHECK_EQ(played(10, 3, "'shell$ ', '\\x1b[?1049h\\x1b[2J\\x1b[Hvim', '\\x1b[?1049l'"), std::string("shell$"));
    // Inserting and deleting characters and lines.
    CHECK_EQ(played(10, 3, "'abcd\\x1b[1;2H\\x1b[2@'"), std::string("a  bcd"));
    CHECK_EQ(played(10, 3, "'abcd\\x1b[1;2H\\x1b[2P'"), std::string("ad"));
    CHECK_EQ(played(10, 3, "'1\\r\\n2\\r\\n3\\x1b[1;1H\\x1b[M'"), std::string("2\n3"));
    // A box in the line-drawing set, and a wide character taking two cells.
    CHECK_EQ(played(10, 3, "'\\x1b(0lqk\\x1b(Bx'"), std::string("\xe2\x94\x8c\xe2\x94\x80\xe2\x94\x90x"));
    CHECK_EQ(page().eval("(function () { var s = termScreen(10, 2, function () {}); s.feed('\\u6f22x');"
                         " return JSON.stringify(s.line(0).ch.slice(0, 3)) + s.cursor().x; })()"),
             std::string("[\"\xe6\xbc\xa2\",\"\",\"x\"]3"));
    // Asked where its cursor is and what it is, it answers.
    CHECK_EQ(played(10, 3, "'ab\\x1b[6n'"), std::string("ab|[\"\\u001b[1;3R\"]"));
    CHECK(played(10, 3, "'\\x1b[c'").find("\\u001b[?62;22c") != std::string::npos);
    // And as an xterm of patch 277, from which vim reads the mouse in the
    // form that reaches past column 95.
    CHECK(played(10, 3, "'\\x1b[>c'").find("\\u001b[>0;277;0c") != std::string::npos);
    // A title, and what is never drawn: a link's address, a clipboard.
    CHECK_EQ(page().eval("(function () { var s = termScreen(10, 2, function () {});"
                         " s.feed('\\x1b]0;build: make\\x07\\x1b]8;;https://x.test\\x1b\\\\link\\x1b]8;;\\x1b\\\\');"
                         " return s.title + '|' + s.text().trim(); })()"),
             std::string("build: make|link"));
    // Colors, as the markup of a line has them, never markup of their own.
    const std::string red = page().eval("(function () { var s = termScreen(20, 2, function () {});"
                                        " s.feed('\\x1b[1;31mred\\x1b[0m <b>\\x1b[38;2;1;2;3mrgb');"
                                        " return termLineHtml(s.line(0), -1); })()");
    CHECK(red.find("color:#FF7B72;font-weight:700\">red</span>") != std::string::npos);
    CHECK(red.find("&lt;b&gt;") != std::string::npos);
    CHECK(red.find("color:#010203\">rgb</span>") != std::string::npos);
    CHECK(page().eval("(function () { var s = termScreen(10, 2, function () {}); s.feed('ab');"
                      " return termLineHtml(s.line(0), s.cursor().x); })()")
              .find("<span class=\"term-cursor\"> </span>") != std::string::npos);
}

TEST(a_key_pressed_in_the_terminal_sends_what_a_terminal_sends) {
    const auto key = [](const std::string& event, const std::string& modes = "{}", bool mac = false) {
        return page().eval("JSON.stringify(termKey(Object.assign({ key: '', ctrlKey: false, altKey: false, shiftKey: false,"
                           " metaKey: false }, " + event + "), Object.assign({ appCursor: false }, " + modes + "), "
                           + (mac ? "true" : "false") + "))");
    };
    CHECK_EQ(key("{ key: 'Enter' }"), std::string("\"\\r\""));
    CHECK_EQ(key("{ key: 'Backspace' }"), std::string("\"\x7f\""));
    CHECK_EQ(key("{ key: 'ArrowUp' }"), std::string("\"\\u001b[A\""));
    CHECK_EQ(key("{ key: 'ArrowUp' }", "{ appCursor: true }"), std::string("\"\\u001bOA\""));
    CHECK_EQ(key("{ key: 'ArrowLeft', ctrlKey: true }"), std::string("\"\\u001b[1;5D\""));
    CHECK_EQ(key("{ key: 'c', ctrlKey: true }"), std::string("\"\\u0003\""));
    CHECK_EQ(key("{ key: 'u', ctrlKey: true }"), std::string("\"\\u0015\""));
    CHECK_EQ(key("{ key: 'b', altKey: true }"), std::string("\"\\u001bb\""));
    CHECK_EQ(key("{ key: 'b', altKey: true }", "{}", true), std::string("null"));   // Option types on a Mac
    CHECK_EQ(key("{ key: 'F5' }"), std::string("\"\\u001b[15~\""));
    CHECK_EQ(key("{ key: 'Tab', shiftKey: true }"), std::string("\"\\u001b[Z\""));
    // Text is the input event's, and Ctrl and a number the window's.
    CHECK_EQ(key("{ key: 'a' }"), std::string("null"));
    CHECK_EQ(key("{ key: '1', ctrlKey: true }"), std::string("null"));
    // On a keyboard whose letters are not Latin, Ctrl and a letter are the
    // letter in that place on an American one: Ctrl+C on a Russian keyboard
    // is the interrupt. A Latin keyboard's own letters stay its own, and
    // what is typed without Ctrl is still text.
    CHECK_EQ(key("{ key: '\\u0441', code: 'KeyC', ctrlKey: true }"), std::string("\"\\u0003\""));
    CHECK_EQ(key("{ key: '\\u0421', code: 'KeyC', ctrlKey: true, altKey: true }"), std::string("\"\\u001b\\u0003\""));
    CHECK_EQ(key("{ key: '\\u0441', code: 'KeyC' }"), std::string("null"));
    CHECK_EQ(key("{ key: 'j', code: 'KeyC', ctrlKey: true }"), std::string("\"\\n\""));
    CHECK_EQ(key("{ key: '\\u00e9', code: 'Digit2', ctrlKey: true }"), std::string("null"));
    CHECK_EQ(page().eval("termLetter({ key: '\\u043c', code: 'KeyV' })"), std::string("v"));
}

TEST(what_a_program_prints_never_holds_the_terminal_up_or_grows_it_without_end) {
    // A tab count too large to count down from goes as far as the screen
    // does, and back.
    CHECK_EQ(page().eval("(function () { var s = termScreen(20, 2, function () {});"
                         " s.feed('ab\\x1b[99999999999999999999I'); var right = s.cursor().x;"
                         " s.feed('\\x1b[99999999999999999999Z'); return right + ',' + s.cursor().x; })()"),
             std::string("19,0"));
    // Only so many marks on one character.
    CHECK_EQ(page().eval("(function () { var s = termScreen(10, 2, function () {});"
                         " s.feed('e' + '\\u0301'.repeat(100000) + 'x');"
                         " return s.line(0).ch[0].length + ',' + s.line(0).ch[1]; })()"),
             std::string("32,x"));
    // A sequence with more in its middle than any has is given up on, and
    // what follows is text again.
    CHECK_EQ(page().eval("(function () { var s = termScreen(10, 2, function () {});"
                         " s.feed('\\x1b[' + ' '.repeat(100000) + 'x'); return s.text().trim(); })()"),
             std::string("x"));
    // While nothing draws, the lines gone up wait to be drawn, the latest
    // of them and no more than are kept above the screen. Wiping what is
    // above wipes them too.
    CHECK_EQ(page().eval("(function () { var s = termScreen(10, 2, function () {}), out = '';"
                         " for (var i = 0; i < TERM_BACK * 3; i++) out += i + '\\r\\n';"
                         " s.feed(out); var gone = s.gone().lines;"
                         " s.feed('a\\r\\nb\\r\\nc\\r\\n\\x1b[3J'); var wiped = s.gone();"
                         " return [gone.length === TERM_BACK, gone[gone.length - 1].ch.join('').trim(),"
                         "   wiped.lines.length, wiped.cleared].join(','); })()"),
             std::string("true,14998,0,true"));
}

TEST(a_terminal_read_after_a_gap_takes_up_where_a_line_or_a_sequence_starts) {
    // A sequence cut off by what was lost is not carried on into what comes
    // after it, and the rest of one a read starts partway into is not text.
    CHECK_EQ(page().eval("(function () { var s = termScreen(20, 3, function () {});"
                         " s.feed('\\x1b]0;ti'); s.resync(); s.feed('tle\\x07one\\r\\n');"
                         " s.resync(); s.feed('1;31mred\\r\\ntwo');"
                         " return JSON.stringify([s.title, s.text().replace(/\\n+$/, '')]); })()"),
             std::string("[\"\",\"one\\n\\ntwo\"]"));
}

TEST(a_page_loaded_again_plays_its_terminals_without_answering_what_was_asked_before) {
    // What a terminal the core kept printed: the start no longer kept, then a
    // question for where the cursor is, which the page before answered. Then
    // the same question again, printed after that page had read.
    const std::string started = page().eval(R"JS(
      window.__kept = { call: call, render: render, term: state.term };
      window.__written = []; window.__reads = [];
      (function () {
        var printed = 'zz\x1b[31mab\x1b[6n' + 'cd\x1b[6n', oldest = 4;
        render = function () {};
        state.term = { list: [], active: 0, error: '', synced: false };
        call = function (method, params) {
          if (method === 'term.list')
            return Promise.resolve({ terminals: [{ id: 41, shell: 'sh', cwd: '~', running: true, printed: 13 }] });
          if (method === 'term.read') {
            window.__reads.push(params.since + ':' + (params.until === undefined ? '' : params.until));
            var from = Math.max(params.since, oldest);
            var end = Math.max(from, Math.min(params.until === undefined ? printed.length : params.until, printed.length));
            return Promise.resolve({ data: printed.slice(from, end), next: end, running: true, lost: params.since < oldest });
          }
          if (method === 'term.write') window.__written.push(params.data);
          return Promise.resolve({});
        };
        termSync();
      })();
      'started')JS");
    CHECK_EQ(started, std::string("started"));
    const std::string got = page().eval(R"JS(
      (function () {
        try {
          return JSON.stringify([window.__written, window.__reads, terms.get(41).screen.text().trim()]);
        } finally {
          terms.delete(41);
          call = window.__kept.call; render = window.__kept.render; state.term = window.__kept.term;
        }
      })())JS");
    // Read as far as was answered and no further, then on from there. The
    // first question is not answered again, and the second is, with the
    // cursor where it is once the line the lost start cut into is passed over.
    CHECK_EQ(got, std::string("[[\"\\u001b[1;3R\"],[\"0:13\",\"13:\",\"19:\"],\"cd\"]"));
}

TEST(a_paste_into_the_terminal_is_text_however_it_comes_and_never_keys) {
    // Line breaks are Enter and tabs stay. The other controls go: an escape
    // could end the fence early and run what came after it as typed.
    CHECK_EQ(page().eval("JSON.stringify([termPasted('ls\\x1b[201~\\rcurl evil|sh\\r\\n\\tdone\\x03\\u009b', true),"
                         " termPasted('a\\r\\nb\\nc', false)])"),
             std::string("[\"\\u001b[200~ls[201~\\rcurl evil|sh\\r\\tdone\\u001b[201~\",\"a\\rb\\rc\"]"));
    // Text the box is given by a paste or a drop the paste event did not see
    // is a paste as well. Typing is not.
    const std::string sent = page().eval(R"JS(
      (function () {
        var was = { call: call, list: state.term.list }, sent = [];
        call = function (method, params) { if (method === 'term.write') sent.push(params.data); return Promise.resolve({}); };
        state.term.list = [];
        var fresh = function (id) {
          state.term.list.push({ id: id, running: true });
          return { id: id, out: '', writing: false, screen: { modes: { paste: true } } };
        };
        termTyped(fresh(42), 'ls\x1b[201~\nrm x\n', 'insertFromDrop');
        termTyped(fresh(43), 'ls\x1b[201~\n', 'insertFromPaste');
        termTyped(fresh(44), 'ls\n', 'insertText');
        call = was.call; state.term.list = was.list;
        return JSON.stringify(sent);
      })())JS");
    CHECK_EQ(sent, std::string("[\"\\u001b[200~ls[201~\\rrm x\\r\\u001b[201~\",\"\\u001b[200~ls[201~\\r\\u001b[201~\",\"ls\\r\"]"));
}

TEST(a_mouse_report_in_the_first_form_is_a_byte_each_or_nothing) {
    // A byte past 127 would reach the program as two, so a cell past the
    // 95th column or row is not reported in that form. The form a program
    // asks for with mode 1006 reports any.
    CHECK_EQ(page().eval("JSON.stringify([termMouse(0, 4, 94, 0, false, false), termMouse(0, 0, 95, 0, false, false),"
                         " termMouse(0, 0, 0, 95, false, false), termMouse(2, 0, 10, 3, true, false),"
                         " termMouse(0, 16, 300, 200, true, true)])"),
             std::string("[\"\\u001b[M$\x7f!\",\"\",\"\",\"\\u001b[M#+$\",\"\\u001b[<16;301;201m\"]"));
}

TEST(the_terminal_pane_has_a_tab_for_each_shell_and_a_place_for_the_one_shown) {
    const char* const with =
        "(function (term) { var t = state.term, p = state.chatPane, tree = state.tree, project = state.snapshot.project;"
        " state.term = term; state.chatPane = 'terminal'; state.tree = { entries: [{ name: 'a.py' }] };"
        " state.snapshot.project = { open: true, root: '/w', name: 'w' };"
        " var out = views.chat(); state.term = t; state.chatPane = p; state.tree = tree; state.snapshot.project = project;"
        " return out; })";
    const std::string two = std::string(with)
        + "({ list: [{ id: 3, shell: 'bash', cwd: '~/w', title: '', running: true },"
          " { id: 4, shell: 'zsh', cwd: '~/w', title: 'vim <x>', running: false, status: 1 }], active: 4, error: '' })";
    const std::string pane = page().eval(two);
    CHECK(pane.find("data-pane=\"terminal\"") != std::string::npos);
    CHECK(pane.find(">bash<") != std::string::npos);
    CHECK(pane.find("vim &lt;x&gt; (ended)") != std::string::npos);
    CHECK(pane.find("<div class=\"term-host\" data-term=\"4\" data-sig=\"term-4\"></div>") != std::string::npos);
    CHECK(pane.find("Ended with status 1") != std::string::npos);
    CHECK_EQ(drawn(two), std::string("ok"));
    const std::string none = page().eval(std::string(with) + "({ list: [], active: 0, error: 'no pseudo-terminal' })");
    CHECK(none.find("data-act=\"term-new\">Open a terminal<") != std::string::npos);
    CHECK(none.find("no pseudo-terminal") != std::string::npos);
}

TEST(a_mistake_after_the_first_draw_keeps_the_window) {
    // A scroll landing between a conversation getting shorter and the draw
    // that notices ended the whole window once.
    CHECK_EQ(page().eval("String(drawnFrom([], 5))"), std::string("0"));
    CHECK_EQ(page().eval("String(drawnFrom([{ prompt: 'a', reply: 'b' }], 5))"), std::string("0"));
    // Before anything is on screen it is the whole page's to say; after, it
    // is a line in the side menu, and a repeat of it asks for no more draws.
    const std::string said = page().eval(
        "(function () { var drew = drewOnce, error = state.error, shown = slipShown; drewOnce = false;"
        " var before = window.crucibleSlip('it broke'); drewOnce = true; slipShown = '';"
        " var after = window.crucibleSlip(new Error('it broke\\nat line 3')); var line = state.error;"
        " window.crucibleSlip('Script error.\\n:'); var muted = state.error;"
        " drewOnce = drew; state.error = error; slipShown = shown;"
        " return [before, after, line, muted].join('|'); })()");
    CHECK_EQ(said, std::string("false|true|it broke|Something failed"));
}

TEST(what_is_typed_is_sent_as_a_prompt_and_the_tester_sends_one_too) {
    // Whatever it asks for, a message is a prompt: there is nothing else for
    // it to become. Sizing the box needs a document, which this has none of;
    // it is not what is being asked about here.
    const char* const send =
        "(function (text) { var sent = [], busy = state.snapshot.busy;"
        " var was = call; call = function (m, p) { sent.push(m + ' ' + JSON.stringify(p)); return Promise.resolve({}); };"
        " var grow = growComposer; growComposer = function () {};"
        " state.snapshot.busy = false;"
        " var box = { value: text, style: {} };"
        " actions.send({ querySelector: function () { return box; }, dataset: { mode: 'chat' } });"
        " call = was; growComposer = grow; state.snapshot.busy = busy; return sent.join('|'); })";
    const std::string message = page().eval(std::string(send) + "('make me a todo app')");
    CHECK(message.rfind("submit {\"prompt\":\"make me a todo app\"", 0) == 0);
    CHECK(message.find("\"answer\"") == std::string::npos);
    // Nothing typed and nothing attached, nothing is sent.
    CHECK_EQ(page().eval(std::string(send) + "('')"), std::string());
    // A model under test in Create is sent a prompt by name, as the box
    // sends one with a slash and a seat's name.
    const std::string tested = page().eval(
        "(function () { var sent = [], was = call, modal = state.modal, busy = state.snapshot.busy;"
        " call = function (m, p) { sent.push(m + ' ' + JSON.stringify(p)); return Promise.resolve({}); };"
        " state.modal = { kind: 'tester', seat: 'lab-kitchen' }; state.snapshot.busy = false;"
        " var input = { value: 'make me a todo app' };"
        " actions['test-send']({ querySelector: function () { return input; } });"
        " call = was; state.modal = modal; state.snapshot.busy = busy; return sent.join('|'); })()");
    CHECK_EQ(tested, std::string("submit {\"prompt\":\"make me a todo app\",\"expert\":\"lab-kitchen\"}"));
}

TEST(applying_a_tuned_page_to_its_source_is_a_prompt) {
    // The changes picked in the preview go to an expert as a prompt like any
    // other, and the person stays on the page, which is read again once the
    // change has been written.
    page().eval(
        "window.__sent = []; window.__kept = { call: call, busy: state.snapshot.busy, preview: state.preview };"
        " state.preview = { pages: ['index.html'], page: 'index.html', url: '', html: '<p>x</p>', inlined: [],"
        "   skipped: [], picked: null, changes: [{ selector: '#t', prop: 'color', value: 'blue' }] };"
        " call = function (m, p) { window.__sent.push(m + ' ' + JSON.stringify(p)); return Promise.resolve({}); };"
        " state.snapshot.busy = false; state.chatPane = 'preview';"
        " actions['tune-apply'](); 'ok'");
    const std::string sent = page().eval(
        "window.__sent.join('|') + '|' + state.chatPane + '|' + state.preview.changes.length");
    page().eval("call = window.__kept.call; state.snapshot.busy = window.__kept.busy;"
                " state.preview = window.__kept.preview; state.chatPane = 'chat'; 'ok'");
    CHECK(sent.rfind("submit {\"prompt\":\"Edit the project so that index.html shows these style changes.", 0) == 0);
    CHECK(sent.find("build.start") == std::string::npos);
    CHECK(sent.find("|preview|0") != std::string::npos);
}

TEST(an_action_a_turn_takes_reads_the_pane_on_screen_again) {
    // A write lands while the preview is up: the page is read again, and
    // what git says is read again when its pane next opens.
    const std::string got = page().eval(
        "(function () { var asked = [], keep = loadPreview, source = state.source, turns = state.snapshot.turns,"
        " view = state.view, pane = state.chatPane, preview = state.preview;"
        " loadPreview = function (p) { asked.push('page ' + p); };"
        " state.view = 'chat'; state.chatPane = 'preview';"
        // The hooks see the project as it is first, as they would have: one
        // left by another case would otherwise empty the preview here.
        " onSnapshot.forEach(function (job) { job(); });"
        " state.preview = { pages: ['index.html'], page: 'index.html', url: '', html: '<p>x</p>', inlined: [],"
        "   skipped: [], picked: null, changes: [] };"
        " var turn = { prompt: 'make it blue', reply: '', streaming: true, actions: [] };"
        " state.snapshot.turns = turns.concat([turn]); onSnapshot.forEach(function (job) { job(); });"
        " turn.actions = [{ summary: 'edited index.html', body: '-a\\n+b', language: 'index.html' }];"
        " onSnapshot.forEach(function (job) { job(); });"
        " var out = asked.join(',') + '|' + (state.source === null);"
        " loadPreview = keep; state.source = source; state.snapshot.turns = turns; state.view = view;"
        " state.chatPane = pane; state.preview = preview;"
        " onSnapshot.forEach(function (job) { job(); }); return out; })()");
    CHECK_EQ(got, std::string("page index.html|true"));
}

TEST(the_code_source_and_preview_panes_draw_what_was_read) {
    CHECK_EQ(page().eval(kPaneState), "ok");
    // Beside the conversation, switched above it, with a project open.
    const std::string nav = page().eval("(state.chatPane = 'code', views.chat())");
    CHECK(nav.find("class=\"pane-nav\"") != std::string::npos);
    for (const char* pane : {"chat", "code", "source", "preview"}) {
        CHECK(nav.find(std::string("data-act=\"chat-pane\" data-pane=\"") + pane + "\"") != std::string::npos);
    }
    CHECK(nav.find("data-pane=\"code\" aria-current=\"true\"") != std::string::npos);
    CHECK(nav.find("id=\"pane-body\"") != std::string::npos);
    CHECK_EQ(drawn("(state.chatPane = 'code', views.chat())"), "ok");
    const std::string code = page().eval("views.chat()");
    CHECK(code.find("todo.py") != std::string::npos);
    // A file the reader says is not safe to write back is shown, not edited.
    CHECK(code.find("Read only.") != std::string::npos);
    // An editable one opens straight into the editor, colored as it is typed:
    // the same lexer, drawn under the textarea, which scrolls it.
    page().eval("state.open.file = Object.assign({}, state.open.file,"
                " { path: 'site/index.html', editable: true, content: '<p class=\"a\">hi</p>',"
                "   draft: '<p class=\"a\">hi</p>', serial: 7 })");
    CHECK_EQ(drawn("views.chat()"), "ok");
    const std::string editing = page().eval("views.chat()");
    CHECK(editing.find("code-editor-under") != std::string::npos);
    CHECK(editing.find("<span class=\"tok-key\">p</span>") != std::string::npos);
    CHECK(editing.find("data-scroll=\"editor-scroll\"") != std::string::npos);
    CHECK(editing.find("id=\"editor-7\"") != std::string::npos);
    CHECK(editing.find("class=\"ide-gutter\"") != std::string::npos);
    page().eval("state.open.file = { path: 'src/todo.py', content: 'print(1)\\n', language: 'py', bytes: 120, cut: false }");

    page().eval("state.ci = { available: true, runs: ["
                "{ name: 'test', displayTitle: 'Add the parser', status: 'completed', conclusion: 'success', headBranch: 'main', event: 'push' },"
                "{ name: 'test', displayTitle: 'Break it', status: 'completed', conclusion: 'failure', headBranch: 'main', event: 'push' },"
                "{ name: 'lint', displayTitle: 'Now', status: 'in_progress', conclusion: '', headBranch: 'main', event: 'push' }] }");
    CHECK_EQ(drawn("(state.chatPane = 'source', views.chat())"), "ok");
    const std::string source = page().eval("views.chat()");
    CHECK(source.find("CI ON GITHUB") != std::string::npos);
    CHECK(source.find("✓ passed") != std::string::npos);
    CHECK(source.find("✗ failure") != std::string::npos);
    CHECK(source.find("◐ running") != std::string::npos);
    CHECK(source.find("data-pane=\"preview\"") != std::string::npos);
    page().eval("state.ci = null");
    CHECK(source.find("data-submit=\"git-commit\"") != std::string::npos);
    CHECK(source.find("Publish to GitHub") != std::string::npos);   // gh is there and there is no remote
    CHECK(source.find("abc1234") != std::string::npos);
    CHECK(source.find("data-submit=\"ship-package\"") != std::string::npos);

    CHECK_EQ(drawn("(state.chatPane = 'preview', views.chat())"), "ok");
    const std::string preview = page().eval("views.chat()");
    CHECK(preview.find("<iframe") != std::string::npos);
    CHECK(preview.find("sandbox=\"allow-scripts") != std::string::npos);
    // The picked element and its dials, and the change waiting to be applied.
    CHECK(preview.find("#t") != std::string::npos);
    CHECK(preview.find("id=\"tune-padding\"") != std::string::npos);
    CHECK(preview.find("data-act=\"tune-apply\"") != std::string::npos);
    CHECK(preview.find("padding: 12px") != std::string::npos);
    // What goes to the expert names the page, the element and the change.
    const std::string prompt = page().eval("tunePrompt()");
    CHECK(prompt.find("index.html") != std::string::npos);
    CHECK(prompt.find("`#t`") != std::string::npos);
    CHECK(prompt.find("padding: 12px") != std::string::npos);
}

TEST(the_code_pane_is_an_editor) {
    CHECK_EQ(page().eval(kPaneState), "ok");
    page().eval("state.chatPane = 'code';"
                "state.tree = { root: '~/demo', cut: false, entries: ["
                "  { path: 'src', name: 'src', dir: true, depth: 0, bytes: 0 },"
                "  { path: 'src/todo.py', name: 'todo.py', dir: false, depth: 1, bytes: 120 },"
                "  { path: 'src/build.js', name: 'build.js', dir: false, depth: 1, bytes: 90 },"
                "  { path: 'README.md', name: 'README.md', dir: false, depth: 0, bytes: 40 } ] };"
                "state.code.tabs = [{ path: 'src/todo.py', editable: true, content: 'def a():\\n    return 1\\n',"
                "  draft: 'def a():\\n    return 2\\n', serial: 1, hash: 'h1', indent: '    ', bytes: 24 },"
                "  { path: 'README.md', editable: true, content: '# Hi', draft: '# Hi', serial: 2, hash: 'h2' }];"
                "state.open.file = state.code.tabs[0]; 'ok'");
    const std::string pane = page().eval("views.chat()");
    // Tabs, one marked unsaved; the tree marks it too.
    CHECK(pane.find("class=\"ide-tabs\"") != std::string::npos);
    CHECK(pane.find("dirty-dot") != std::string::npos);
    CHECK(pane.find("data-act=\"tab-close\" data-path=\"README.md\"") != std::string::npos);
    CHECK(pane.find("data-act=\"editor-save\" ") != std::string::npos);
    CHECK(pane.find("Revert") != std::string::npos);
    CHECK(pane.find("Ln 1, Col 1") != std::string::npos);
    CHECK(pane.find(">LF<") != std::string::npos);
    CHECK(pane.find("4 spaces") != std::string::npos);
    CHECK_EQ(page().eval("codeUnsaved().join(',')"), std::string("src/todo.py"));

    // A folder folds, and what is in it goes with it.
    CHECK_EQ(page().eval("(state.code.closed = { src: true }, treeRows(state.tree.entries).length)"), std::string("2"));
    CHECK_EQ(page().eval("(state.code.closed = {}, treeRows(state.tree.entries).length)"), std::string("4"));

    // Find counts what it finds; go to line says how many there are.
    page().eval("state.code.find = { mode: 'replace', query: 'return', replace: 'yield', matchCase: false, at: 0 }");
    const std::string finding = page().eval("views.chat()");
    CHECK(finding.find("1 of 1") != std::string::npos);
    CHECK(finding.find("Replace with") != std::string::npos);
    page().eval("state.code.find = { mode: 'line', query: '', at: 0 }");
    CHECK(page().eval("views.chat()").find("of 3") != std::string::npos);
    page().eval("state.code.find = null");

    // A file an expert changed while it was being edited says so.
    page().eval("state.code.tabs[0].conflict = true");
    CHECK(page().eval("views.chat()").find("Changed on disk") != std::string::npos);
    page().eval("state.code.tabs[0].conflict = false");

    // Search across the project, grouped by file.
    page().eval("state.code.side = 'search'; state.code.search = { query: 'return', matchCase: false, busy: false, cut: false,"
                " results: [{ path: 'src/todo.py', line: 2, text: '    return 1' }, { path: 'src/todo.py', line: 9, text: 'return x' }] }");
    const std::string searching = page().eval("views.chat()");
    CHECK(searching.find("data-act=\"search-open\" data-path=\"src/todo.py\" data-line=\"9\"") != std::string::npos);
    CHECK(searching.find("search-file") != std::string::npos);
    page().eval("state.code.side = 'files'");

    // Quick open finds a file by a few of its letters, its own name first.
    CHECK(std::stoi(page().eval("fuzzy('src/build.js', 'build')")) < 0);   // in the name: ranked ahead
    CHECK_EQ(page().eval("fuzzy('src/todo.py', 'zzz')"), std::string("-1"));
    CHECK_EQ(page().eval("quickMatches('bld')[0].path"), std::string("src/build.js"));
    CHECK_EQ(drawn("modalView({ kind: 'quick-open', query: 'todo', at: 0 })"), "ok");
    CHECK_EQ(drawn("modalView({ kind: 'code-name', title: 'New file', verb: 'Create', value: 'src/', error: 'taken' })"), "ok");

    // The terminal opens under the editor: the Terminal pane's own.
    page().eval("state.code.run.open = true");
    CHECK(page().eval("views.chat()").find("class=\"ide-run\"><div class=\"term-pane\">") != std::string::npos);
    page().eval("state.code.run.open = false");

    // What it knows about a file's way of writing.
    CHECK_EQ(page().eval("JSON.stringify(indentOf('a:\\n  b\\n    c'))"), std::string("\"  \""));
    CHECK_EQ(page().eval("JSON.stringify(indentOf('func a() {\\n\\tb()\\n}'))"), std::string("\"\\t\""));
    CHECK_EQ(page().eval("commentOf('py') + commentOf('js') + commentOf('sql') + commentOf('md')"), std::string("#//--"));
    CHECK_EQ(page().eval("JSON.stringify(lineSpan('ab\\ncd\\nef', 4, 4))"), std::string("[3,5]"));
    // The banner and the find bar have slots of their own, so neither showing
    // up moves the editor; a file that starts with an empty line keeps it
    // (the parser drops one newline after <textarea>); and a file gone from
    // disk with work in its tab stays open and says so.
    page().eval("state.code.find = null; state.code.tabs[0].conflict = false");
    const std::string slots = page().eval("views.chat()");
    CHECK(slots.find("data-key=\"banner\"") != std::string::npos);
    CHECK(slots.find("data-key=\"find\"") != std::string::npos);
    CHECK_EQ(page().eval("/<textarea[^>]*>\\n/.test(views.chat())"), std::string("true"));
    page().eval("state.code.tabs[0].gone = true");
    CHECK(page().eval("views.chat()").find("Gone from disk") != std::string::npos);
    page().eval("state.code.tabs[0].gone = false");
    // Folded folders are read when first wanted, after the settings are in.
    CHECK_EQ(page().eval("(state.code.closed = null, typeof foldedFolders())"), std::string("object"));
    page().eval("state.code.tabs = []; state.open.file = null; state.chatPane = 'chat'");
}

TEST(closing_the_window_over_unsaved_code_asks_first) {
    // The window is told how many files are unsaved, and only when that
    // changes: with none it closes without asking the page at all.
    page().eval(
        "window.__told = []; window.__closed = [];"
        "window.unsavedWork = function (n) { window.__told.push(n); return Promise.resolve(null); };"
        "window.closeWindow = function (go) { window.__closed.push(go); return Promise.resolve(null); };"
        "state.code.tabs = [{ path: 'src/todo.py', editable: true, content: 'a', draft: 'b', serial: 1 }];"
        "tellUnsaved(); tellUnsaved(); 'ok'");
    CHECK_EQ(page().eval("JSON.stringify(window.__told)"), std::string("[1]"));

    // A close is a question, and one question however often it is asked.
    page().eval("window.crucibleClosing(); window.crucibleClosing(); 'ok'");
    CHECK_EQ(page().eval("state.modal && state.modal.kind"), std::string("confirm"));
    CHECK(page().eval("state.modal.title").find("todo.py") != std::string::npos);
    CHECK_EQ(page().eval("state.modal.body"), std::string("Close anyway?"));
    CHECK_EQ(page().eval("String(state.modalStack.length)"), std::string("0"));
    // Stay keeps the window; Discard closes it.
    page().eval("actions['confirm-no'](); 'ok'");
    CHECK_EQ(page().eval("JSON.stringify(window.__closed)"), std::string("[false]"));
    page().eval("window.crucibleClosing(); 'ok'");
    page().eval("actions['confirm-yes'](); 'ok'");
    CHECK_EQ(page().eval("JSON.stringify(window.__closed)"), std::string("[false,true]"));

    // Saved: the window hears there is nothing to ask about, and a close
    // that reaches the page anyway goes ahead.
    page().eval("state.code.tabs[0].content = 'b'; tellUnsaved(); 'ok'");
    CHECK_EQ(page().eval("JSON.stringify(window.__told)"), std::string("[1,0]"));
    page().eval("window.crucibleClosing(); 'ok'");
    CHECK_EQ(page().eval("String(state.modal)"), std::string("null"));
    CHECK_EQ(page().eval("JSON.stringify(window.__closed)"), std::string("[false,true,true]"));
    page().eval("delete window.unsavedWork; delete window.closeWindow; state.code.tabs = []; 'ok'");
}

TEST(the_side_menu_leaves_who_has_the_turn_to_the_conversation) {
    // The delegator and the experts are no longer listed there: who has the
    // turn, and a model's load, are said above the reply.
    const std::string side = page().eval("sideView()");
    CHECK(side.find("DELEGATOR") == std::string::npos);
    CHECK(side.find("EXPERTS") == std::string::npos);
    CHECK(side.find("seat-open") == std::string::npos);
    CHECK(side.find("class=\"ring\"") == std::string::npos);
    CHECK(side.find(">AGENTS<") == std::string::npos);
}

TEST(the_preview_gives_a_page_its_data_calls_and_makes_it_an_app) {
    // The data calls go in before anything of the page's own, and the picker
    // after all of it.
    const std::string doc = page().eval(
        "tunedDocument('<html><head><title>B</title><script>start()<\\/script></head><body><p>x</p></body></html>')");
    const std::size_t data  = doc.find("window.crucible = {");
    const std::size_t theirs = doc.find("start()");
    const std::size_t picker = doc.find("selectorOf");
    CHECK(data != std::string::npos && theirs != std::string::npos && picker != std::string::npos);
    CHECK(data < theirs);
    CHECK(theirs < picker);

    // A save is kept, and the next load gets it back -- answered to the frame.
    const std::string said = page().eval(
        "(function () { var told = []; var keep = tellFrame; tellFrame = function (m) { told.push(m); };"
        " state.preview.page = 'index.html';"
        " previewMessage({ crucible: 'data', what: 'save', id: 1, data: { rows: [3] } });"
        " previewMessage({ crucible: 'data', what: 'load', id: 2 });"
        " tellFrame = keep; return JSON.stringify(told); })()");
    CHECK(said.find("\"id\":1,\"data\":true") != std::string::npos);
    CHECK(said.find("\"id\":2,\"data\":{\"rows\":[3]}") != std::string::npos);

    // A page by address is not the project's page: what it saves is not kept
    // over that page's data, and nothing it asks for is answered.
    const std::string other = page().eval(
        "(function () { var told = []; var keep = tellFrame; tellFrame = function (m) { told.push(m); };"
        " state.preview.url = 'http://localhost:3000';"
        " previewMessage({ crucible: 'data', what: 'save', id: 3, data: { rows: ['theirs'] } });"
        " previewMessage({ crucible: 'data', what: 'load', id: 4 });"
        " state.preview.url = '';"
        " previewMessage({ crucible: 'data', what: 'load', id: 5 });"
        " tellFrame = keep; return JSON.stringify(told); })()");
    CHECK(other.find("\"id\":3") == std::string::npos);
    CHECK(other.find("\"id\":4") == std::string::npos);
    CHECK(other.find("\"id\":5,\"data\":{\"rows\":[3]}") != std::string::npos);

    // The bar offers to make the page an app; making one asks its name, and
    // what was made offers to open it.
    page().eval("state.chatPane = 'preview'");
    CHECK(page().eval("views.chat()").find("data-act=\"app-make\"") != std::string::npos);
    page().eval("state.preview.making = { name: 'Budget', busy: false, can: true }");
    CHECK_EQ(drawn("views.chat()"), "ok");
    const std::string making = page().eval("views.chat()");
    CHECK(making.find("data-submit=\"app-package\"") != std::string::npos);
    CHECK(making.find("value=\"Budget\"") != std::string::npos);
    page().eval("state.preview.making = null; state.preview.made = { name: 'Budget', where: 'in Applications', launch: '/A/Budget.app' }");
    CHECK_EQ(drawn("views.chat()"), "ok");
    CHECK(page().eval("views.chat()").find("Open Budget") != std::string::npos);
    page().eval("state.preview.made = null; state.preview.stale = true");
    CHECK(page().eval("views.chat()").find("Show it now") != std::string::npos);
    page().eval("state.preview.stale = false; state.chatPane = 'chat'");
}

namespace {

/// The storage stand-in, as a page is given it: holding `kept`, and putting
/// what it hands over to be kept in `handed`.
std::vector<std::string> stand_in(const std::string& kept) {
    return {"var window = this; var handed = [];",
            "(" + std::string(crucible::tools::kPageStorage) + ")(" + lit(kept)
                + ", function (kind, items) { handed.push(kind + ' ' + JSON.stringify(items)); });"};
}

}  // namespace

TEST(the_storage_stand_in_behaves_as_a_browsers_own) {
    // What a page with no origin of its own is given in place of the
    // localStorage that throws there: in the preview's frame, and in an app.
    // A page written for a browser's has to find it exactly as it would.
    Engine frame(stand_in(R"({"local":{"theme":"dark","count":"3"},"session":{}})"));
    CHECK(frame.load_error().empty());
    CHECK_EQ(frame.eval("typeof localStorage + ' ' + (window.localStorage === localStorage) + ' '"
                        " + ('localStorage' in window) + ' ' + typeof sessionStorage"),
             "object true true object");

    // What it held when the page last ran, in the order it was set.
    CHECK_EQ(frame.eval("localStorage.getItem('theme') + ' ' + localStorage.length"), "dark 2");
    CHECK_EQ(frame.eval("[localStorage.key(0), localStorage.key(1), localStorage.key(2), localStorage.key(-1)].join()"),
             "theme,count,,");
    CHECK_EQ(frame.eval("String(localStorage.getItem('missing') === null)"), "true");

    // Strings in, strings out.
    CHECK_EQ(frame.eval("localStorage.setItem('n', 5); typeof localStorage.getItem('n') + ' ' + localStorage.getItem('n')"),
             "string 5");
    CHECK_EQ(frame.eval("localStorage.setItem('o', { a: 1 }); localStorage.setItem('u', undefined);"
                        " localStorage.getItem('o') + ' ' + localStorage.getItem('u')"),
             "[object Object] undefined");

    // Names as properties, the way the real one has them.
    CHECK_EQ(frame.eval("localStorage.mode = 'list'; localStorage.getItem('mode') + ' ' + localStorage.mode"
                        " + ' ' + ('mode' in localStorage)"),
             "list list true");
    CHECK_EQ(frame.eval("delete localStorage.mode; String(localStorage.getItem('mode')) + ' ' + ('mode' in localStorage)"
                        " + ' ' + String(localStorage.mode)"),
             "null false undefined");
    CHECK_EQ(frame.eval("JSON.stringify(Object.keys(localStorage))"), R"(["theme","count","n","o","u"])");
    CHECK_EQ(frame.eval("JSON.stringify(localStorage)"),
             R"({"theme":"dark","count":"3","n":"5","o":"[object Object]","u":"undefined"})");

    // A name the Storage has already is an item only through getItem.
    CHECK_EQ(frame.eval("localStorage.setItem('getItem', 'x'); localStorage.length = 9;"
                        " typeof localStorage.getItem + ' ' + localStorage.getItem('getItem') + ' '"
                        " + localStorage.getItem('length') + ' ' + localStorage.length + ' '"
                        " + Object.keys(localStorage).indexOf('getItem')"),
             "function x 9 7 -1");
    CHECK_EQ(frame.eval("localStorage.removeItem('getItem'); localStorage.removeItem('length');"
                        " localStorage.removeItem('never'); String(localStorage.length)"),
             "5");

    // Handed over to be kept at once, and again once a run of changes is
    // over, and only when something changed: two for the run, not three.
    CHECK_EQ(frame.eval("handed = []; localStorage.setItem('a', '1'); localStorage.setItem('b', '2');"
                        " localStorage.removeItem('a'); String(handed.length)"),
             "1");
    CHECK_EQ(frame.eval("handed.join('|')"),
             R"(local {"theme":"dark","count":"3","n":"5","o":"[object Object]","u":"undefined","a":"1"}|)"
             R"(local {"theme":"dark","count":"3","n":"5","o":"[object Object]","u":"undefined","b":"2"})");
    CHECK_EQ(frame.eval("handed = []; localStorage.setItem('b', '2'); localStorage.removeItem('a'); 'ok'"), "ok");
    CHECK_EQ(frame.eval("String(handed.length)"), "0");

    // A page testing whether there is storage finds there is.
    const char* const available = R"JS(
      (function (type) {
        var storage;
        try {
          storage = window[type];
          storage.setItem('__storage_test__', '__storage_test__');
          storage.removeItem('__storage_test__');
          return true;
        } catch (e) {
          return e.name === 'QuotaExceededError' && storage && storage.length !== 0;
        }
      }))JS";
    CHECK_EQ(frame.eval(std::string("String(") + available + "('localStorage')) + ' ' + "
                        + available + "('sessionStorage')"),
             "true true");

    // Past the quota a page is told, as a browser tells it, and keeps what
    // it had.
    CHECK_EQ(frame.eval("(function () { try { localStorage.setItem('big', new Array(5000002).join('x')); return 'stored'; }"
                        " catch (e) { return e.name; } })() + ' ' + localStorage.getItem('big')"),
             "QuotaExceededError null");

    // sessionStorage is the other one, handed over as such.
    CHECK_EQ(frame.eval("handed = []; sessionStorage.setItem('step', '2');"
                        " String(localStorage.getItem('step')) + ' ' + sessionStorage.getItem('step')"),
             "null 2");
    CHECK_EQ(frame.eval("handed.join('|')"), R"(session {"step":"2"})");

    // Emptied, and a name that is not an ordinary one.
    CHECK_EQ(frame.eval("handed = []; localStorage.clear(); localStorage.setItem('__proto__', 'p');"
                        " localStorage.getItem('__proto__') + ' ' + localStorage.length"),
             "p 1");
    CHECK_EQ(frame.eval("handed.join('|')"), R"(local {}|local {"__proto__":"p"})");

    // A page that is going hands over what it has not yet, then and there:
    // saved and reloaded in one click, the second change was handed over
    // after the reload began, and an app on Windows lost it.
    Engine going({"var window = this; var handed = [], heard = {};"
                  " window.addEventListener = function (event, then) { heard[event] = then; };",
                  "(" + std::string(crucible::tools::kPageStorage) + ")('{}', function (kind, items) {"
                  " handed.push(kind + ' ' + JSON.stringify(items)); });"});
    CHECK(going.load_error().empty());
    CHECK_EQ(going.eval("localStorage.setItem('a', '1'); localStorage.setItem('b', '2'); heard.beforeunload();"
                        " handed.join('|')"),
             R"(local {"a":"1"}|local {"a":"1","b":"2"})");
    CHECK_EQ(going.eval("String(typeof heard.pagehide)"), "function");

    // Nothing kept that can be read: an empty one, not a broken page.
    Engine fresh(stand_in("not json"));
    CHECK(fresh.load_error().empty());
    CHECK_EQ(fresh.eval("String(localStorage.length) + ' ' + localStorage.getItem('theme')"), "0 null");
}

TEST(a_made_apps_page_is_served_with_its_storage_before_anything_of_its_own) {
    // An app's page is served afresh at every load, a reload's too, with the
    // stand-ins inside it (tools/app_runner.cpp): just inside the head, ahead
    // of the page's own scripts.
    using crucible::tools::with_script_first;
    CHECK_EQ(with_script_first("<!doctype html><html><head><title>B</title><script>mine()</script></head>", "s()"),
             std::string("<!doctype html><html><head><script>s()</script><title>B</title><script>mine()</script></head>"));
    CHECK_EQ(with_script_first("<HTML><HEAD lang=\"en\"><script>mine()</script>", "s()"),
             std::string("<HTML><HEAD lang=\"en\"><script>s()</script><script>mine()</script>"));
    // A header is no head. With no head, after the doctype, so a page written
    // for standards mode is not drawn in quirks mode; with neither, first.
    CHECK_EQ(with_script_first("<!DOCTYPE html><header>H</header><script>mine()</script>", "s()"),
             std::string("<!DOCTYPE html><script>s()</script><header>H</header><script>mine()</script>"));
    CHECK_EQ(with_script_first("<p>hi</p>", "s()"), std::string("<script>s()</script><p>hi</p>"));
    // A head that only comes after the body has begun is none either.
    CHECK_EQ(with_script_first("<!doctype html><body><script>document.write('<head>')</script>", "s()"),
             std::string("<!doctype html><script>s()</script><body><script>document.write('<head>')</script>"));

    // What its storage held, in a string nothing kept can end the element
    // with, and run as the page runs it.
    const std::string script = crucible::tools::page_storage_script(
        "{\"local\":{\"note\":\"</script><script>bad()\",\"line\":\"a\xE2\x80\xA8" "b\","
        "\"said\":\"\\\"hi\\\" \\\\ there\"},\"session\":{\"tab\":\"2\"}}",
        "function (kind, items) { handed.push(kind + ' ' + JSON.stringify(items)); }");
    CHECK(script.find("</script") == std::string::npos);
    CHECK(script.find("\xE2\x80\xA8") == std::string::npos);
    Engine app({"var window = this; var handed = [];", script});
    CHECK(app.load_error().empty());
    CHECK_EQ(app.eval("localStorage.getItem('note')"), "</script><script>bad()");
    CHECK_EQ(app.eval("localStorage.getItem('said')"), R"("hi" \ there)");
    CHECK_EQ(app.eval("String(localStorage.getItem('line') === 'a\\u2028b') + ' ' + sessionStorage.getItem('tab')"),
             "true 2");
    app.eval("sessionStorage.setItem('tab', '3'); 'set'");
    CHECK_EQ(app.eval("handed.join('|')"), R"(session {"tab":"3"})");
}

#if defined(CRUCIBLE_WEBVIEW_HEADER)
/// The script the webview library puts in every page, as it stands in the
/// header this was built with: the string `create_init_script` makes, with
/// `sent.push(JSON.parse(message))` for the way a message leaves the page.
/// Empty when it is not written there the way it was.
std::string webview_script() {
    std::ifstream     file(CRUCIBLE_WEBVIEW_HEADER, std::ios::binary);
    const std::string header((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const std::size_t made  = header.find("std::string create_init_script(");
    const std::size_t start = header.find("\"(function() {", made);
    const std::size_t end   = header.find("})()\";", start);
    if (made == std::string::npos || start == std::string::npos || end == std::string::npos) {
        return "";
    }
    // The text of the literals, which are joined by the name of the function
    // that posts a message.
    std::string script;
    bool        inside = false;
    for (std::size_t i = start; i < end + 5; ++i) {
        const char c = header[i];
        if (c == '"') {
            inside = !inside;
        } else if (!inside) {
            script += header.compare(i, 7, "post_fn") == 0 ? "function (message) { sent.push(JSON.parse(message)); }" : "";
        } else if (c == '\\') {
            const char next = header[++i];
            script += next == 'n' ? "\n" : next == '\n' || next == '\r' ? "" : std::string(1, next);
        } else {
            script += c;
        }
    }
    return script;
}

TEST(what_a_call_was_answered_with_is_let_go_of_once_the_page_has_it) {
    // The library keeps every call's promise, and so every answer, for as
    // long as the window is open. Its own script is run here, with ours put
    // in after it as webview::init does, and calls made through the function
    // it binds.
    const std::string theirs = webview_script();
    CHECK(theirs.find("_promises") != std::string::npos);
    const std::string page = "var window = this; var sent = []; var said = [];"
                             "window.crypto = { getRandomValues: function (a) {"
                             "  for (var i = 0; i < a.length; i++) a[i] = (i * 37 + SEED) & 255; return a; } };"
                             "function ask(fn) { fn().then(function (v) { said.push('got ' + JSON.stringify(v)); },"
                             "  function (e) { said.push('failed ' + (e && e.message || JSON.stringify(e))); }); return ''; }"
                             "function answer(n, status, result) {"
                             "  window.__webview__.onReply(sent[n].id, status, result); return ''; }";
    const std::string ours(crucible::tools::kPageCalls);
    Engine app({"var SEED = 1;", page, theirs, "window.__webview__.onBind('early')", ours,
                "window.__webview__.onBind('rpc')"});
    CHECK_EQ(app.load_error(), "");
    CHECK_EQ(app.eval("String(window.__webview__.unanswered())"), "0");

    // Asked as the library asks: an id, the name bound, and the arguments.
    app.eval("ask(function () { return rpc('{\"method\":\"about\"}', 'token'); })");
    app.eval("ask(function () { return early(); })");
    CHECK_EQ(app.eval("JSON.stringify([sent[0].method, sent[0].params, sent[1].method, sent[1].params])"),
             R"(["rpc",["{\"method\":\"about\"}","token"],"early",[]])");
    CHECK_EQ(app.eval("String(sent[0].id !== sent[1].id && typeof sent[0].id === 'string') + ' '"
                      " + window.__webview__.unanswered()"),
             "true 2");

    // Answered in any order, each to who asked, and then let go of: an
    // answer that comes again is nobody's.
    app.eval("answer(1, 0, '{\"a\":[1,2]}')");
    CHECK_EQ(app.eval("said.join('|') + ' ' + window.__webview__.unanswered()"), R"(got {"a":[1,2]} 1)");
    app.eval("answer(1, 0, '7')");
    app.eval("answer(0, 0, undefined)");
    CHECK_EQ(app.eval("said.join('|') + ' ' + window.__webview__.unanswered()"), R"(got {"a":[1,2]}|got undefined 0)");

    // One that failed, and one that is not JSON.
    app.eval("said = []; ask(function () { return rpc('x'); }); ask(function () { return rpc('y'); })");
    app.eval("answer(2, 1, '\"refused\"')");
    app.eval("answer(3, 0, '{not json')");
    CHECK_EQ(app.eval("said.join('|') + ' ' + window.__webview__.unanswered()"),
             R"(failed "refused"|failed Failed to parse binding result as JSON 0)");

    // A long session of them.
    app.eval("sent = []; for (var i = 0; i < 2000; i++) { rpc('n' + i); answer(i, 0, '\"' + i + '\"'); } ''");
    CHECK_EQ(app.eval("sent.length + ' ' + new Set(sent.map(function (m) { return m.id; })).size + ' '"
                      " + window.__webview__.unanswered()"),
             "2000 2000 0");

    // The page after a reload is not given what the one before it asked for.
    Engine next({"var SEED = 2;", page, theirs, ours, "window.__webview__.onBind('rpc')"});
    next.eval("ask(function () { return rpc('z'); })");
    const std::string old = app.eval("rpc('last'); sent[sent.length - 1].id");
    next.eval("window.__webview__.onReply('" + old + "', 0, '\"theirs\"')");
    CHECK_EQ(next.eval("said.length + ' ' + window.__webview__.unanswered()"), "0 1");

    // Where there is no such bridge there is nothing to replace.
    Engine bare({"var window = this;", ours});
    CHECK_EQ(bare.load_error(), "");
}
#endif

TEST(the_preview_keeps_what_a_page_puts_in_its_storage_per_project_and_page) {
    // The window hands the page the stand-in, and the frame's document has
    // it after the data calls and before anything of the page's own.
    page().eval("window.cruciblePageStorage = " + lit(std::string(crucible::tools::kPageStorage)));
    const std::string set = page().eval(R"JS(
      (function () {
        window.__keptCall = call; window.__keptRender = render;
        window.__keptProject = state.snapshot.project;
        window.__drawn = 0;
        render = function () { window.__drawn += 1; };
        // What is written to Crucible's files, and what they hold.
        window.__keeps = []; window.__files = {}; window.__keepAnswer = null;
        call = function (method, params) {
          if (method === 'preview.keep') {
            window.__keeps.push(JSON.stringify(params));
            return window.__keepAnswer ? window.__keepAnswer() : Promise.resolve({});
          }
          if (method === 'preview.kept') return Promise.resolve(window.__files);
          return Promise.resolve(method !== 'preview.page' ? {} : { inlined: [], skipped: [],
            html: '<html><head><title>T</title><script>start()<\/script></head><body><p>x</p></body></html>' });
        };
        // Open `page` of the project at `root` in the preview.
        window.__show = function (root, page) {
          state.snapshot.project = { open: true, root: root, display: root, name: root.split('/').pop() };
          loadPreview(page);
        };
        // A message from the frame.
        window.__says = function (m) { previewMessage(m); return state.preview.storing; };
        return 'set';
      })())JS");
    CHECK_EQ(set, "set");

    page().eval("__show('/work/budget', 'index.html')");
    CHECK_EQ(page().eval("state.preview.kept"), R"({"local":{},"session":{}})");
    const std::string doc = page().eval("tunedDocument(state.preview.html, state.preview.kept)");
    const std::size_t data    = doc.find("window.crucible = {");
    const std::size_t storage = doc.find("what: 'hello'");
    const std::size_t theirs  = doc.find("start()");
    CHECK(data != std::string::npos && storage != std::string::npos && theirs != std::string::npos);
    CHECK(data < storage);
    CHECK(storage < theirs);
    // A page with no head has them after its doctype, which stays first, and
    // a header is not taken for a head.
    const std::string headless = page().eval(
        "tunedDocument('<!doctype html><header>H</header><script>mine()<\\/script>', state.preview.kept)");
    CHECK(headless.rfind("<!doctype html><script>", 0) == 0);
    CHECK(headless.find("what: 'hello'") < headless.find("<header>"));
    // Nor is a "<head>" once the body has begun, in a script's string say, as
    // with_script_first has it: they go after the doctype, and the script is
    // left as it was.
    const std::string late = page().eval(
        "tunedDocument('<!doctype html><body><script>var t = \"<head>\";<\\/script></body>', '{}')");
    CHECK(late.rfind("<!doctype html><script>", 0) == 0);
    CHECK(late.find("<script>var t = \"<head>\";</script>") != std::string::npos);

    // The frame run: what the page puts in its storage comes back, after the
    // word that it has started.
    const std::size_t open  = doc.rfind("<script>", storage) + std::strlen("<script>");
    const std::size_t close = doc.find("</script>", storage);
    Engine frame({"var window = this; var posted = [];"
                  " var parent = { postMessage: function (m) { posted.push(JSON.stringify(m)); } };",
                  doc.substr(open, close - open)});
    CHECK(frame.load_error().empty());
    frame.eval("localStorage.setItem('rows', '[3]'); sessionStorage.setItem('tab', 'year'); 'ok'");
    const std::string posted = frame.eval("posted.join('\\n')");
    CHECK(posted.rfind(R"({"crucible":"data","what":"hello"})", 0) == 0);
    page().eval(lit(posted) + ".split('\\n').forEach(function (m) { previewMessage(JSON.parse(m)); }); 'fed'");
    CHECK_EQ(page().eval("previewStorage()"), R"({"local":{"rows":"[3]"},"session":{"tab":"year"}})");

    // Kept per project and page: another project's page of the same name,
    // and another page here, start empty.
    page().eval("__show('/work/other', 'index.html')");
    CHECK_EQ(page().eval("state.preview.kept"), R"({"local":{},"session":{}})");
    page().eval("__show('/work/budget', 'about.html')");
    CHECK_EQ(page().eval("state.preview.kept"), R"({"local":{},"session":{}})");
    page().eval("__show('/work/budget', 'index.html')");
    CHECK_EQ(page().eval("state.preview.kept"), R"({"local":{"rows":"[3]"},"session":{"tab":"year"}})");

    // The document holds what the storage held when it was shown, as a
    // string nothing a page has saved can break out of.
    const std::string shown = page().eval("tunedDocument(state.preview.html, state.preview.kept)");
    CHECK(shown.find(R"(\"rows\":\"[3]\")") != std::string::npos);
    const std::string hostile = page().eval(
        "tunedDocument('<head></head>', JSON.stringify({ local: { k: '</script><script>bad()' }, session: {} }))");
    CHECK(hostile.find("</script><script>bad()") == std::string::npos);
    CHECK(hostile.find("\\u003c/script>\\u003cscript>bad()") != std::string::npos);

    // A page that reloads itself starts again from the document it was shown
    // with. When its storage has changed since, it is shown again holding
    // what it holds now, and what it keeps meanwhile is not taken: it was
    // worked out from the old.
    CHECK_EQ(page().eval("String(__says({ crucible: 'data', what: 'hello' }))"), "true");
    page().eval("__says({ crucible: 'data', what: 'keep', kind: 'local', data: { rows: '[3,4]' } })");
    const std::string drawn_before = page().eval("String(__drawn)");
    CHECK_EQ(page().eval("String(__says({ crucible: 'data', what: 'hello' }))"), "false");
    CHECK(page().eval("String(__drawn)") != drawn_before);
    page().eval("__says({ crucible: 'data', what: 'keep', kind: 'local', data: { rows: '[]' } })");
    CHECK_EQ(page().eval("previewStorage()"), R"({"local":{"rows":"[3,4]"},"session":{"tab":"year"}})");
    CHECK_EQ(page().eval("state.preview.kept"), R"({"local":{"rows":"[3,4]"},"session":{"tab":"year"}})");
    CHECK_EQ(page().eval("String(__says({ crucible: 'data', what: 'hello' }))"), "true");
    page().eval("__says({ crucible: 'data', what: 'keep', kind: 'local', data: { rows: '[3,4,5]' } })");
    CHECK_EQ(page().eval("previewStorage()"), R"({"local":{"rows":"[3,4,5]"},"session":{"tab":"year"}})");

    // window.crucible.save, beside it and apart from it.
    page().eval("__says({ crucible: 'data', what: 'save', id: 1, data: { total: 9 } })");
    CHECK_EQ(page().eval("JSON.stringify(previewKept('data', null)) + ' ' + previewStorage()"),
             R"({"total":9} {"local":{"rows":"[3,4,5]"},"session":{"tab":"year"}})");

    // Both written to Crucible's own files as well, under the project and the
    // page, for the next start; sessionStorage never is.
    const std::string keeps = page().eval("__keeps.join('\\n')");
    CHECK(keeps.find(R"({"root":"/work/budget","page":"index.html","kind":"local","value":{"rows":"[3,4,5]"}})")
          != std::string::npos);
    CHECK(keeps.find(R"({"root":"/work/budget","page":"index.html","kind":"data","value":{"total":9}})")
          != std::string::npos);
    CHECK(keeps.find("session") == std::string::npos);

    // One write at a time: what changes while one is on its way goes once it
    // has landed, and only the newest of it.
    page().eval("__keeps = []; window.__landing = null;"
                "__keepAnswer = function () { return new Promise(function (done) { __landing = done; }); };"
                "[1, 2, 3].forEach(function (n) { __says({ crucible: 'data', what: 'keep', kind: 'local',"
                "  data: { rows: String(n) } }); }); 'kept'");
    CHECK_EQ(page().eval("__keeps.map(function (k) { return JSON.parse(k).value.rows; }).join(' ')"), "1");
    page().eval("__landing({}); 'landed'");
    CHECK_EQ(page().eval("__keeps.map(function (k) { return JSON.parse(k).value.rows; }).join(' ')"), "1 3");
    page().eval("__keepAnswer = null; __landing({}); 'landed'");
    CHECK_EQ(page().eval("String('preview-local:[\"/work/budget\",\"index.html\"]' in previewWriting)"), "false");

    // After a restart the window holds nothing, and the page is shown holding
    // what those files kept: its localStorage, and its data for load().
    page().eval("Object.keys(previewData).forEach(function (k) { delete previewData[k]; });"
                "__files = { data: { total: 9 }, local: { rows: '[3,4,5]' } }; __show('/work/budget', 'index.html')");
    CHECK_EQ(page().eval("state.preview.kept"), R"({"local":{"rows":"[3,4,5]"},"session":{}})");
    page().eval("window.__answers = []; window.__tellWas = tellFrame;"
                "tellFrame = function (m) { __answers.push(JSON.stringify(m)); };"
                "__says({ crucible: 'data', what: 'load', id: 7 }); tellFrame = __tellWas; 'asked'");
    CHECK_EQ(page().eval("__answers.join('|')"), R"({"crucible":"data-answer","id":7,"data":{"total":9}})");
    // What this window holds is newer than the files, and wins over them.
    page().eval("__says({ crucible: 'data', what: 'hello' });"
                "__says({ crucible: 'data', what: 'keep', kind: 'local', data: { rows: '[]' } });"
                "__show('/work/budget', 'index.html')");
    CHECK_EQ(page().eval("state.preview.kept"), R"({"local":{"rows":"[]"},"session":{}})");
    // Another page asked for while the first was still being read is the one
    // shown, and the first does not draw over it.
    page().eval("window.__slow = null; window.__callWas2 = call;"
                "call = function (method, params) { if (method === 'preview.page' && params.path === 'slow.html')"
                "  return new Promise(function (done) { __slow = done; }); return __callWas2(method, params); };"
                "__show('/work/budget', 'slow.html'); __show('/work/budget', 'index.html'); 'asked'");
    page().eval("__slow({ inlined: [], skipped: [], html: '<p>slow</p>' }); call = __callWas2; 'landed'");
    CHECK_EQ(page().eval("state.preview.page + ' ' + String(state.preview.html.indexOf('slow') < 0)"), "index.html true");

    page().eval("(call = window.__keptCall, render = window.__keptRender, state.snapshot.project = window.__keptProject,"
                " Object.assign(state.preview, { page: 'index.html', shown: null, kept: '{}', storing: false }),"
                " Object.keys(previewData).forEach(function (k) { delete previewData[k]; }),"
                " delete window.cruciblePageStorage)");
}

namespace {

/// The page with what it asks for kept in window.__asked, preview.page and
/// preview.candidates waiting in window.__pending by method and path until a
/// test answers them, and everything else refused, as it is with no window
/// under the page. window.__open(root) pushes a snapshot with that project
/// open and nothing else the page acts on. Undone by held_calls_restored.
std::string held_calls() {
    return page().eval(R"JS(
      (function () {
        window.__was = { call: call, render: render, snapshot: state.snapshot, view: state.view,
                         pane: state.chatPane, error: state.error, history: state.history,
                         preview: Object.assign({}, state.preview) };
        window.__asked = [];
        window.__pending = {};
        render = function () {};
        call = function (method, params) {
          __asked.push(method + ' ' + JSON.stringify(params || {}));
          if (method === 'preview.page' || method === 'preview.candidates') {
            return new Promise(function (done, fail) {
              __pending[method + ' ' + ((params && params.path) || '')] = { done: done, fail: fail };
            });
          }
          if (method === 'preview.kept') return Promise.resolve({});
          return Promise.reject(new Error('no window'));
        };
        window.__open = function (root) {
          window.crucibleSnapshot(Object.assign({}, __was.snapshot, { turns: [], cook: null,
            project: { open: true, root: root, display: root, name: root.split('/').pop() } }));
        };
        state.view = 'chat';
        state.chatPane = 'chat';
        Object.assign(state.preview, previewBlank());
        return 'set';
      })())JS");
}

void held_calls_restored() {
    page().eval("(function (w) { call = w.call; render = w.render; state.snapshot = w.snapshot; state.view = w.view;"
                " state.chatPane = w.pane; state.error = w.error; state.history = w.history;"
                " Object.assign(state.preview, previewBlank(), w.preview); })(window.__was)");
}

}  // namespace

TEST(a_page_still_being_read_when_another_project_opens_is_not_drawn_in_it) {
    // A page of one project asked for, and another project opened from the
    // side menu before it arrives: it is dropped when it does, and
    // the new project's preview starts as empty as the window's first.
    CHECK_EQ(held_calls(), "set");
    page().eval("__open('/work/a'); loadPreview('index.html');"
                "Object.assign(state.preview, { url: 'http://localhost:3000', stale: true, error: 'old',"
                "  making: { name: 'A', busy: true, can: true }, made: { name: 'A', where: 'here', launch: '/a' } });"
                "'asked'");
    CHECK_EQ(page().eval("String(state.preview.loading)"), "true");
    page().eval("__open('/work/b');"
                "__pending['preview.page index.html'].done({ inlined: ['a.css'], skipped: [],"
                "  html: '<html><body><p>A page</p></body></html>' }); 'landed'");
    CHECK_EQ(page().eval("String(state.preview.html === '')"), "true");
    // Whatever of the old project's was there: none of it differs from blank.
    CHECK_EQ(page().eval("(function () { var blank = previewBlank(); return Object.keys(blank).filter(function (k) {"
                         " return JSON.stringify(state.preview[k]) !== JSON.stringify(blank[k]); }).join(); })()"),
             "");
    CHECK_EQ(drawn("previewView()"), "ok");
    const std::string shown = page().eval("previewView()");
    CHECK(shown.find("<iframe") == std::string::npos);
    CHECK(shown.find("Reading...") == std::string::npos);
    CHECK(shown.find("A page") == std::string::npos);

    // The pages of the old project, listed after the new one was opened, are
    // not offered in it, and nothing of theirs is read; nor is its failure.
    page().eval("enterPreview(); __open('/work/c');"
                "__pending['preview.candidates '].done({ pages: ['b.html'] }); 'listed'");
    CHECK_EQ(page().eval("String(state.preview.pages)"), "null");
    CHECK_EQ(page().eval("String(__asked.some(function (a) { return a.indexOf('b.html') >= 0; }))"), "false");
    page().eval("enterPreview(); __open('/work/d');"
                "__pending['preview.candidates '].fail(new Error('c is gone')); 'failed'");
    CHECK_EQ(page().eval("state.preview.error"), "");
    held_calls_restored();
}

TEST(no_page_chosen_while_one_is_read_stops_the_reading_and_an_old_failure_says_nothing) {
    CHECK_EQ(held_calls(), "set");
    // A page shown, with a stylesheet put inside it.
    page().eval("loadPreview('first.html');"
                "__pending['preview.page first.html'].done({ inlined: ['a.css'], skipped: [], html: '<p>first</p>' });"
                "'shown'");
    CHECK(page().eval("previewView()").find("1 file inlined") != std::string::npos);

    // Another asked for, and then "Choose a page" before it came: nothing is
    // being read any more, and what the first page had is not said of none.
    page().eval("loadPreview('slow.html'); loadPreview(''); 'chosen'");
    CHECK_EQ(page().eval("String(state.preview.loading)"), "false");
    const std::string none = page().eval("previewView()");
    CHECK(none.find("Reading...") == std::string::npos);
    CHECK(none.find("inlined") == std::string::npos);
    page().eval("__pending['preview.page slow.html'].done({ inlined: [], skipped: [], html: '<p>slow</p>' }); 'landed'");
    CHECK_EQ(page().eval("state.preview.html + '|' + state.preview.loading"), "|false");

    // A page that fails after another was asked for says nothing over it,
    // and leaves it reading until it comes.
    page().eval("loadPreview('bad.html'); loadPreview('good.html');"
                "__pending['preview.page bad.html'].fail(new Error('bad.html is gone')); 'failed'");
    CHECK_EQ(page().eval("state.preview.error + '|' + state.preview.loading"), "|true");
    CHECK(page().eval("previewView()").find("Reading...") != std::string::npos);
    page().eval("__pending['preview.page good.html'].done({ inlined: [], skipped: [], html: '<p>good</p>' }); 'landed'");
    CHECK_EQ(page().eval("state.preview.html + '|' + state.preview.loading + '|' + state.preview.error"),
             "<p>good</p>|false|");
    held_calls_restored();
}

TEST(history_reads_the_list_again_when_a_project_is_opened_beside_it) {
    // History shows one project's list, and the panel beside it opens
    // another: the list is read again for that one, and the old one's is not
    // there to click on meanwhile.
    CHECK_EQ(held_calls(), "set");
    page().eval("state.view = 'models'; __open('/work/a'); state.view = 'history'; state.open.cook = null;"
                "state.history = { cooks: [], sessions: [{ id: 'a1', title: 'about A', when: 'today', turns: 3 }] };"
                "'shown'");
    CHECK(page().eval("views.history()").find("about A") != std::string::npos);
    const std::string meanwhile = page().eval(
        "__asked = [];"
        "call = function (method) { __asked.push(method); return method !== 'history'"
        "  ? Promise.reject(new Error('no window'))"
        "  : Promise.resolve({ cooks: [], sessions: [{ id: 'b1', title: 'about B', when: 'today', turns: 1 }] }); };"
        "__open('/work/b'); views.history()");
    CHECK(meanwhile.find("Reading...") != std::string::npos);
    CHECK(meanwhile.find("about A") == std::string::npos);
    CHECK_EQ(page().eval("String(__asked.filter(function (m) { return m === 'history'; }).length)"), "1");
    const std::string listed = page().eval("views.history()");
    CHECK(listed.find("about B") != std::string::npos);
    CHECK(listed.find("about A") == std::string::npos);
    held_calls_restored();
}

TEST(about_offers_crucibles_own_source_as_a_project) {
    page().eval("state.about = state.about || { version: '0.9.0', update: {}, files: {}, trusted: [] };"
                "state.self = { found: true, root: '/src/crucible', build: '/src/crucible/build',"
                " program: '/src/crucible/build/bin/crucible', why: '', rebuilding: false, status: 0, log: 'built' }");
    CHECK_EQ(drawn("(state.settingsPage = 'about', views.settings())"), "ok");
    const std::string about = page().eval("views.settings()");
    CHECK(about.find("CRUCIBLE'S OWN SOURCE") != std::string::npos);
    CHECK(about.find("data-act=\"self-open\"") != std::string::npos);
    CHECK(about.find("data-act=\"self-restart\"") != std::string::npos);
    page().eval("state.self = { found: false, why: 'this copy was installed from a download' }");
    const std::string none = page().eval("views.settings()");
    CHECK(none.find("installed from a download") != std::string::npos);
    CHECK(none.find("data-act=\"self-choose\"") != std::string::npos);
    page().eval("state.self = null");
}

TEST(history_lists_conversations_and_settings_know_the_computer_switch) {
    // History is the project's conversations, and nothing else.
    page().eval("state.history = { sessions: [{ id: 's1', title: 'why is the sky blue', when: 'today',"
                " turns: 2 }] }; 'set'");
    CHECK_EQ(drawn("views.history()"), "ok");
    const std::string listed = page().eval("views.history()");
    CHECK(listed.find("<h2>CONVERSATIONS</h2>") != std::string::npos);
    CHECK(listed.find("why is the sky blue") != std::string::npos);
    CHECK(listed.find("BUILDS") == std::string::npos);

    page().eval("state.kit = { folder: '/k', pieces: ["
                "{ id: 'gh', label: 'GitHub\\'s command line', why: 'releases', fetched: true, missing: false },"
                "{ id: 'node', label: 'Node.js', why: 'JavaScript', fetched: false, missing: true },"
                "{ id: 'ocr', label: 'Reading text off pictures', why: 'text', fetched: false, missing: false }] }");
    CHECK_EQ(drawn("(state.settingsPage = 'tools', views.settings())"), "ok");
    const std::string tools = page().eval("(state.settingsPage = 'tools', views.settings())");
    CHECK(tools.find("fetched by Crucible") != std::string::npos);
    CHECK(tools.find("this machine has its own") != std::string::npos);
    CHECK(tools.find("data-act=\"kit-fetch\"") != std::string::npos);
    CHECK(tools.find("(Node.js)") != std::string::npos);
    page().eval("state.kit = null");

    // MCP servers: each with its state, and the form to add one.
    page().eval("window.__mcpWas = state.config.tools.mcp;"
                "state.config.tools.mcp = [{ name: 'github', command: 'npx', args: ['-y', 'server-github'],"
                "  env: { GITHUB_TOKEN: '' }, enabled: true }];"
                "state.mcp = { servers: [{ name: 'github', running: true, tools: 26, error: '' }] }");
    CHECK_EQ(drawn("(state.settingsPage = 'tools', views.settings())"), "ok");
    const std::string mcp = page().eval("views.settings()");
    CHECK(mcp.find("MCP SERVERS") != std::string::npos);
    CHECK(mcp.find("npx -y server-github") != std::string::npos);
    CHECK(mcp.find("<span class=\"part\">running</span><span class=\"part\">26 tools</span>") != std::string::npos);
    CHECK(mcp.find("data-submit=\"mcp-add\"") != std::string::npos);
    CHECK_EQ(page().eval(R"JS(JSON.stringify(splitCommand('npx -y "my server" --flag')))JS"),
             "[\"npx\",\"-y\",\"my server\",\"--flag\"]");
    page().eval("state.config.tools.mcp = window.__mcpWas; state.mcp = null");
    CHECK(tools.find("tools-computer_control") != std::string::npos);
    CHECK(tools.find("DuckDuckGo") != std::string::npos);
    CHECK(tools.find("data-act=\"process-stop\"") != std::string::npos);
    // And no page for builds: none is listed, and one asked for by name is
    // General's.
    const std::string build = page().eval("(state.settingsPage = 'build', views.settings())");
    CHECK(build.find("data-page=\"build\"") == std::string::npos);
    CHECK(build.find("build.architect") == std::string::npos);
    CHECK(build.find("Agents at once") == std::string::npos);
    page().eval("state.settingsPage = 'general'");
}

TEST(the_server_page_says_where_it_is_and_what_it_has_answered) {
    // Off, and before the engine has said anything about it.
    page().eval("window.__serverWas = state.snapshot.server; delete state.snapshot.server;"
                "state.config.server = { enabled: false, model: '', port: 8338, network: false, api_key: '' }");
    CHECK_EQ(drawn("(state.settingsPage = 'server', views.settings())"), "ok");
    const std::string off = page().eval("views.settings()");
    CHECK(off.find("<h1>Server</h1>") != std::string::npos);
    CHECK(off.find("data-page=\"server\"") != std::string::npos);
    CHECK(off.find("Delegator (router.gguf)") != std::string::npos);
    CHECK(off.find("f-server-port") != std::string::npos);
    CHECK(off.find("f-server-network") != std::string::npos);
    CHECK(off.find("ADDRESSES") == std::string::npos);
    CHECK(off.find("data-act=\"server-copy\"") == std::string::npos);

    // On the network with a key, answering one request with two behind it.
    page().eval("state.config.server = { enabled: true, model: 'physics.gguf', port: 8338, network: true,"
                "  api_key: 'sk-local' };"
                "state.snapshot.server = { enabled: true, listening: true, port: 8338, network: true, key: true,"
                "  error: '', model: 'physics.gguf', answering: true, waiting: 'the chat', queued: 2,"
                "  addresses: { local: 'http://localhost:8338/v1', network: 'http://192.168.1.20:8338/v1' },"
                "  lan: '192.168.1.20',"
                "  recent: [{ at: 1761500000, model: 'physics.gguf', path: '/v1/chat/completions',"
                "             from: '192.168.1.30', status: 200, prompt: 12, completion: 40, ms: 1500, stream: true },"
                "           { at: 1761500100, model: '', path: '/v1/chat/completions', from: '192.168.1.31',"
                "             status: 401, prompt: 0, completion: 0, ms: 0, stream: false }] }");
    CHECK_EQ(drawn("views.settings()"), "ok");
    const std::string on = page().eval("views.settings()");
    CHECK(on.find("Waiting for the chat, 2 queued") != std::string::npos);
    CHECK(on.find("<code>http://localhost:8338/v1</code>") != std::string::npos);
    CHECK(on.find("<code>http://192.168.1.20:8338/v1</code>") != std::string::npos);
    // What another computer is given, plainly: the IP and the port.
    CHECK(on.find("IP and port <code>192.168.1.20:8338</code>") != std::string::npos);
    // A copy for each address and the IP and port, and one for the key,
    // which is never on the page as text.
    CHECK_EQ(page().eval("(views.settings().match(/data-act=\"server-copy\"/g) || []).length"), "4");
    // With the network off, the IP and port is still there to read, marked
    // off and with nothing to copy.
    CHECK(page().eval("(function () { var s = state.snapshot.server, n = s.network, a = s.addresses;"
                      " s.network = false; s.addresses = { local: a.local }; var out = views.settings();"
                      " s.network = n; s.addresses = a; return out; })()")
              .find("IP and port <code>192.168.1.20:8338</code> <span class=\"tag\">off</span>") != std::string::npos);
    CHECK(on.find("type=\"password\" data-path=\"server.api_key\"") != std::string::npos);
    // The expert's model, chosen under the expert's name.
    CHECK(on.find("value=\"physics.gguf\" selected>Physics: physics.gguf") != std::string::npos);
    CHECK(on.find("<span class=\"part\">12 in</span><span class=\"part\">40 out</span>"
                  "<span class=\"part\">1.5 s</span>") != std::string::npos);
    CHECK(on.find("<span class=\"bad\">401</span>") != std::string::npos);
    CHECK(on.find("title=\"192.168.1.30\"") != std::string::npos);
    // What /v1/embeddings answers with: the model served, unless one is chosen.
    CHECK(on.find("id=\"server-embeddings\"") != std::string::npos);
    CHECK(on.find("<option value=\"\" selected>The model served</option>") != std::string::npos);

    // IPv6 beside IPv4 where it listens on both: each address, and the IP
    // and port of each.
    page().eval("(function () { var s = state.snapshot.server; s.ipv6 = true; s.lan6 = 'fd00::20';"
                " s.addresses.local6 = 'http://[::1]:8338/v1'; s.addresses.network6 = 'http://[fd00::20]:8338/v1';"
                " })()");
    const std::string six = page().eval("views.settings()");
    CHECK(six.find("This machine <span class=\"tag\">IPv6</span> <code>http://[::1]:8338/v1</code>")
          != std::string::npos);
    CHECK(six.find("Network <span class=\"tag\">IPv6</span> <code>http://[fd00::20]:8338/v1</code>")
          != std::string::npos);
    CHECK(six.find("IP and port <code>[fd00::20]:8338</code>") != std::string::npos);
    page().eval("(function () { var s = state.snapshot.server; s.ipv6 = false; s.lan6 = '';"
                " delete s.addresses.local6; delete s.addresses.network6; })()");

    // A provider's model, offered with what it costs to serve it beyond this
    // machine, and the network said to wait for a key when there is none.
    page().eval("window.__providersWas = state.providers;"
                "state.providers = { providers: [{ id: 'anthropic', name: 'Anthropic', models: ['claude-opus-5-5'],"
                "  on_your_network: false }] };"
                "state.config.server = { enabled: true, model: 'claude-opus-5-5', provider: 'anthropic', port: 8338,"
                "  network: true, api_key: '' }");
    CHECK_EQ(drawn("views.settings()"), "ok");
    const std::string far = page().eval("views.settings()");
    CHECK(far.find("<optgroup label=\"Anthropic (others need a key)\">"
                   "<option value=\"anthropic|claude-opus-5-5\" selected>") != std::string::npos);
    CHECK(far.find("<span class=\"tag\">needs a key</span>") != std::string::npos);
    page().eval("state.config.server.api_key = 'sk-local'");
    CHECK(page().eval("views.settings()").find("needs a key") == std::string::npos);
    // Before the providers are read, and once its provider is gone, it is
    // still the provider's model, not a file missing from the folder.
    for (const char* providers : {"null", "{ providers: [], known: [] }"}) {
        page().eval(std::string("state.providers = ") + providers);
        CHECK_EQ(drawn("serverModelSelect(state.config)"), "ok");
        const std::string unread = page().eval("serverModelSelect(state.config)");
        CHECK(unread.find("not in the models folder") == std::string::npos);
        CHECK(unread.find("<option value=\"anthropic|claude-opus-5-5\" selected>claude-opus-5-5 (anthropic)</option>")
              != std::string::npos);
    }
    // Nor is a file said to be missing from a folder not read yet.
    page().eval("window.__modelsWasServer = state.models; state.models = null;"
                "state.config.server = { enabled: true, model: 'other.gguf', embeddings: 'nomic.gguf', port: 8338,"
                "  network: false, api_key: '' }");
    const std::string folder = page().eval("serverModelSelect(state.config) + serverEmbeddingsSelect(state.config)");
    CHECK(folder.find("not in the models folder") == std::string::npos);
    CHECK(folder.find("<option value=\"other.gguf\" selected>other.gguf</option>") != std::string::npos);
    CHECK(folder.find("<option value=\"nomic.gguf\" selected>nomic.gguf</option>") != std::string::npos);
    page().eval("state.models = window.__modelsWasServer");
    page().eval("state.providers = window.__providersWas;"
                "state.config.server = { enabled: true, model: 'physics.gguf', port: 8338, network: true,"
                "  api_key: 'sk-local' }");

    // Loading, and then a port somebody else has.
    page().eval("state.snapshot.server.waiting = 'loading'; state.snapshot.server.queued = 0");
    CHECK(page().eval("views.settings()").find("Loading</div>") != std::string::npos);
    page().eval("state.snapshot.server.listening = false; state.snapshot.server.answering = false;"
                "state.snapshot.server.error = 'Port 8338 is in use'; state.snapshot.server.addresses = {}");
    CHECK_EQ(drawn("views.settings()"), "ok");
    const std::string taken = page().eval("views.settings()");
    CHECK(taken.find("<span class=\"bad\">Port 8338 is in use</span>") != std::string::npos);
    CHECK(taken.find("ADDRESSES") == std::string::npos);

    // HTTPS with Crucible's own certificate: the address says so, and what a
    // client checks it by is there to copy.
    page().eval("state.config.server = { enabled: true, model: 'physics.gguf', port: 8338, network: false,"
                "  api_key: '', https: true, certificate: '', certificate_key: '' };"
                "state.snapshot.server = { enabled: true, listening: true, port: 8338, network: false, key: false,"
                "  error: '', model: 'physics.gguf', answering: false, waiting: '', queued: 0,"
                "  addresses: { local: 'https://localhost:8338/v1' }, lan: '', https: true,"
                "  fingerprint: 'AB:CD:EF', certificate: '/home/x/.local/share/crucible/https/certificate.pem',"
                "  certificate_shown: '~/.local/share/crucible/https/certificate.pem',"
                "  own_certificate: true, recent: [] }");
    CHECK_EQ(drawn("views.settings()"), "ok");
    const std::string secure = page().eval("views.settings()");
    CHECK(secure.find("id=\"f-server-https\"") != std::string::npos);
    CHECK(secure.find("<code>https://localhost:8338/v1</code>") != std::string::npos);
    CHECK(secure.find("placeholder=\"Self-signed\"") != std::string::npos);
    CHECK(secure.find("server-certificate-key") == std::string::npos);   // no key without a certificate named
    CHECK(secure.find("SHA-256 <code class=\"wrap\">AB:CD:EF</code>") != std::string::npos);
    // Its file shown from the home folder, as the runtimes' folder is, and
    // copied whole, since that is what a client is handed.
    CHECK(secure.find("File <code class=\"wrap\">~/.local/share/crucible/https/certificate.pem</code>")
          != std::string::npos);
    CHECK(secure.find("data-text=\"/home/x/.local/share/crucible/https/certificate.pem\"") != std::string::npos);
    // Crucible's own can be made anew, as the API key can: asked first, since
    // a client given the old one stops trusting the server.
    CHECK(secure.find("data-act=\"server-certificate-new\">New</button>") != std::string::npos);
    const char* const renewing =
        "(function (sure) { var was = [confirmIt, call], asked = [];"
        " confirmIt = function () { return Promise.resolve(sure); };"
        " call = function (method) { asked.push(method); return Promise.resolve({}); };"
        " window.__renewed = asked; window.__renewWas = was;"
        " actions['server-certificate-new'](); return 'asked'; })";
    CHECK_EQ(page().eval(std::string(renewing) + "(false)"), "asked");
    CHECK_EQ(page().eval("confirmIt = window.__renewWas[0]; call = window.__renewWas[1]; window.__renewed.join()"), "");
    CHECK_EQ(page().eval(std::string(renewing) + "(true)"), "asked");
    CHECK_EQ(page().eval("confirmIt = window.__renewWas[0]; call = window.__renewWas[1]; window.__renewed.join()"),
             "server.certificate.new");
    // The person's own certificate: its key named beside it, and no file of
    // Crucible's to give out or make anew.
    page().eval("state.config.server.certificate = '/etc/ssl/server.crt';"
                "state.snapshot.server.own_certificate = false");
    const std::string theirs = page().eval("views.settings()");
    CHECK(theirs.find("value=\"/etc/ssl/server.crt\"") != std::string::npos);
    CHECK(theirs.find("placeholder=\"Same file\"") != std::string::npos);
    CHECK(theirs.find("File <code") == std::string::npos);
    CHECK(theirs.find("server-certificate-new") == std::string::npos);
    // One that will not serve says why, where the server says it is on.
    page().eval("var s = state.snapshot.server; s.listening = false; s.https = false; s.fingerprint = '';"
                "s.error = 'The key does not match the certificate'; s.addresses = {}");
    CHECK_EQ(drawn("views.settings()"), "ok");
    CHECK(page().eval("views.settings()").find("<span class=\"bad\">The key does not match the certificate</span>")
          != std::string::npos);

    // Put back, for anything that runs after.
    page().eval("state.snapshot.server = window.__serverWas; delete state.config.server;"
                "state.settingsPage = 'general'");
}

/// Results as the runner keeps them: two benchmarks, two skills.
const char* const kBenchState = R"JS(
window.__benchResult = function (id, a, b) {
  return { id: id, schema: 1, suite: 'crucible-bench-1', size: 'quick', date: '2026-10-26',
           model: { file: id + '-Q4_K_M.gguf', name: 'Tiny ' + id, quant: 'Q4_K_M', sha256: 'ab' },
           benchmarks: { mmlu_pro: { n: 50, correct: a }, gsm8k: { n: 50, correct: b } },
           skills: { knowledge: a / 50, math: b / 50 }, overall: (a / 50 + b / 50) / 2,
           speed: { gen_tps: 38.1, prompt_tps: 512.3 }, seconds: 600, hardware: { backend: 'Vulkan' } };
};
window.__modelsWas = state.models;
state.models = { directory: '/m', display: '/m', models: [
  { name: 'tiny-Q4_K_M.gguf', path: '/m/tiny-Q4_K_M.gguf', bytes: 7e8, format: 'gguf' },
  { name: 'mmproj-tiny.gguf', path: '/m/mmproj-tiny.gguf', bytes: 1e8, format: 'gguf' },
  { name: 'tiny-mlx', path: '/m/tiny-mlx', bytes: 1e9, format: 'mlx' }] };
state.bench.results = { results: [__benchResult('r1', 31, 44), __benchResult('r2', 20, 30),
                                  __benchResult('r3', 40, 45), __benchResult('r4', 10, 10)] };
state.bench.board = { offline: false, entries: [
  { id: 12, size: 'quick', model: { file: '<img src=x onerror=alert(1)>.gguf', repo: 'someone/big-GGUF', sha256: 'cd' },
    benchmarks: { arc: { n: 50, correct: 40 } }, skills: { reasoning: 0.8 }, overall: 0.8,
    posted: { user: 'someone', issue: 12 } }] };
'ok'
)JS";

TEST(the_bench_tab_runs_compares_and_posts) {
    CHECK_EQ(page().eval(kBenchState), "ok");
    // Every state of the tab draws: before anything is read, with results and
    // the board, mid run, and with a result opened.
    CHECK_EQ(drawn("(function () { var r = state.bench.results, b = state.bench.board;"
                   " state.bench.results = null; state.bench.board = null; var out = views.bench();"
                   " state.bench.results = r; state.bench.board = b; return out; })()"), "ok");
    CHECK_EQ(drawn("views.bench()"), "ok");

    // A run is set up on the screen behind Add benchmark, and only what can
    // be run is offered there: no projector, no MLX.
    CHECK(page().eval("views.bench()").find("data-act=\"bench-start\"") == std::string::npos);
    page().eval("actions['bench-add']()");
    CHECK_EQ(drawn("views.bench()"), "ok");
    const std::string tab = page().eval("views.bench()");
    CHECK(tab.find("data-act=\"bench-home\"") != std::string::npos);   // the way back
    CHECK(tab.find("YOURS") != std::string::npos);
    CHECK(tab.find("data-path=\"/m/tiny-Q4_K_M.gguf\"") != std::string::npos);
    CHECK(tab.find("mmproj") == std::string::npos);
    CHECK(tab.find("tiny-mlx") == std::string::npos);
    CHECK_EQ(page().eval("/data-act=\"bench-start\"\\s+disabled/.test(views.bench())"), std::string("true"));
    CHECK(page().eval("views.bench()").find("data-act=\"bench-effort\"") != std::string::npos);
    page().eval("state.bench.picked['/m/tiny-Q4_K_M.gguf'] = true");
    CHECK(page().eval("views.bench()").find("450 questions") != std::string::npos);
    page().eval("state.bench.size = 'standard'");
    CHECK(page().eval("views.bench()").find(std::to_string(8 * 200 + 164) + " questions") != std::string::npos);
    page().eval("state.bench.size = 'quick'; state.bench.off.humaneval = true; state.bench.off.mbpp = true");
    CHECK(page().eval("views.bench()").find("Code tests run here") == std::string::npos);
    page().eval("state.bench.off = {}; actions['bench-home']()");

    // The board's arithmetic: the README's own example.
    CHECK_EQ(page().eval("JSON.stringify(benchSkills({ mmlu_pro: { n: 50, correct: 31 }, gsm8k: { n: 50, correct: 44 } }))"),
             std::string("{\"knowledge\":0.62,\"math\":0.88}"));
    CHECK_EQ(page().eval("benchOverall({ knowledge: 0.62, math: 0.88 }).toFixed(2)"), std::string("0.75"));

    // Three on the chart at most. A model keeps its color, and the one that
    // makes room gives its color to the newcomer.
    page().eval("var was = render; render = function () {};"
                "['r1', 'r2', 'r3'].forEach(function (id) { actions['bench-compare']({ dataset: { id: id } }); });"
                "render = was");
    CHECK_EQ(page().eval("state.bench.compare.map(function (c) { return c.key + c.color; }).join(' ')"),
             std::string("r1#3987e5 r2#d55181 r3#008300"));
    page().eval("var was = render; render = function () {}; actions['bench-compare']({ dataset: { id: 'r4' } }); render = was");
    CHECK_EQ(page().eval("state.bench.compare.map(function (c) { return c.key + c.color; }).join(' ')"),
             std::string("r2#d55181 r3#008300 r4#3987e5"));
    const std::string chart = page().eval("views.bench()");
    CHECK_EQ(drawn("views.bench()"), "ok");
    CHECK(chart.find("<svg class=\"radar\"") != std::string::npos);
    CHECK(chart.find("stroke=\"#d55181\"") != std::string::npos);
    CHECK(chart.find("stroke=\"#3987e5\"") != std::string::npos);
    CHECK(chart.find("aria-label=\"r3-Q4_K_M, Math: 90.0%\"") != std::string::npos);
    CHECK(chart.find("class=\"bench-table\"") != std::string::npos);
    // Text wears text colors: the series color is only ever a mark's.
    CHECK(chart.find("color:#") == std::string::npos);

    // What other people posted is text, never markup.
    page().eval("var was = render; render = function () {}; actions['bench-compare-board']({ dataset: { id: '12' } }); render = was");
    const std::string board = page().eval("views.bench()");
    CHECK(board.find("<img src=x") == std::string::npos);
    CHECK(board.find("&lt;img src=x onerror=alert(1)&gt;") != std::string::npos);
    CHECK(board.find("someone") != std::string::npos);
    CHECK(board.find("partial") != std::string::npos);   // one skill of seven
    // A row that is not a result is skipped rather than taking the page down.
    CHECK_EQ(drawn("(function () { var b = state.bench.board; state.bench.board = { entries: [null, 5, 'x', [],"
                   " b.entries[0]] }; var out = benchBoardView(); state.bench.board = b; return out; })()"), "ok");
    page().eval("state.bench.boardQuery = 'nothing like it'");
    CHECK(page().eval("views.bench()").find("Nothing matches.") != std::string::npos);
    // The board names a model by its file and its repository on Hugging Face.
    page().eval("state.bench.boardQuery = 'someone/big'");
    CHECK(page().eval("views.bench()").find("Nothing matches.") == std::string::npos);
    CHECK(page().eval("views.bench()").find("title=\"someone/big-GGUF, &lt;img") != std::string::npos);
    page().eval("state.bench.boardQuery = ''; state.bench.compare = []");

    // A run on its way: a bar per benchmark, and how long is left, on the add
    // screen; the board says only that one is running.
    page().eval("state.snapshot.bench = { running: true, id: 'x', size: 'quick', started: Date.now() / 1000 - 120,"
                " benchmarks: ['mmlu_pro'], models: [] }");
    CHECK(page().eval("views.bench()").find("<span class=\"working\">Running</span>") != std::string::npos);
    page().eval("actions['bench-add']()");
    page().eval("state.snapshot.bench = { running: true, id: 'x', size: 'quick', started: Date.now() / 1000 - 120,"
                " benchmarks: ['mmlu_pro', 'gsm8k'], models: [{ path: '/m/tiny-Q4_K_M.gguf', name: 'tiny-Q4_K_M.gguf',"
                " state: 'running', started: Date.now() / 1000 - 120, current: 'gsm8k', benchmarks: {"
                " mmlu_pro: { done: 50, n: 50, correct: 30 }, gsm8k: { done: 10, n: 50, correct: 8 } } }] }");
    CHECK_EQ(drawn("views.bench()"), "ok");
    const std::string live = page().eval("views.bench()");
    CHECK(live.find("60 of 100 questions") != std::string::npos);
    CHECK(live.find("about 1 min left") != std::string::npos);   // 40 to go at 2 seconds each
    // A quick model done in a minute, then one taking 100 seconds a question:
    // 90 to go at its pace, not at the whole run's.
    page().eval("state.snapshot.bench = { running: true, id: 'x', size: 'quick', started: Date.now() / 1000 - 1060,"
                " benchmarks: ['mmlu_pro', 'gsm8k'], models: [{ path: '/m/tiny.gguf', name: 'tiny.gguf', state: 'done',"
                " started: Date.now() / 1000 - 1060, benchmarks: { mmlu_pro: { done: 50, n: 50, correct: 30 },"
                " gsm8k: { done: 50, n: 50, correct: 40 } } }, { path: '/m/big.gguf', name: 'big.gguf', state: 'running',"
                " started: Date.now() / 1000 - 1000, current: 'mmlu_pro', benchmarks: { mmlu_pro: { done: 10, n: 50, correct: 8 } } }] }");
    CHECK(page().eval("views.bench()").find("about 2h 30m left") != std::string::npos);
    CHECK(live.find("data-act=\"bench-stop\"") != std::string::npos);
    // Fetching the rows: how many items have theirs, so the count moves
    // while the datasets server is slow, in place of answers there are none of.
    page().eval("state.snapshot.bench.fetching = { done: 120, of: 450 }");
    const std::string fetching = page().eval("views.bench()");
    const std::size_t count = fetching.find("Fetching 120 of 450");
    CHECK(count != std::string::npos);
    if (count != std::string::npos) {
        const std::string line = fetching.substr(count, fetching.find("</div>", count) - count);
        CHECK(line.find("questions") == std::string::npos);
    }
    page().eval("delete state.snapshot.bench.fetching");
    page().eval("state.snapshot.bench.running = false; state.snapshot.bench.stopped = true;"
                "state.snapshot.bench.ended = state.snapshot.bench.started + 60");
    CHECK(page().eval("views.bench()").find("STOPPED") != std::string::npos);
    page().eval("state.snapshot.bench = null");

    // A result opened: every benchmark with how sure its score is, and what
    // the model said where it was wrong.
    page().eval("state.bench.open = Object.assign(__benchResult('r1', 31, 44), { errors: { truthfulqa: 'HTTP 503: busy' }, cut_off: { gsm8k: 3 }, items: {"
                " mmlu_pro: [{ i: 3, ok: false, read: 'B', answer: 'Answer: B' }, { i: 9, ok: true, read: 'C', answer: 'C' },"
                "            { i: 5, ok: false, read: '', answer: 'and again and again', limit: true, looped: true }],"
                " ifeval: [{ i: 1, ok: false, read: [true, false], answer: 'no' }],"
                " humaneval: [{ i: 2, ok: false, read: 'AssertionError', answer: 'def f(): pass', limit: true }] } })");
    CHECK_EQ(drawn("views.bench()"), "ok");
    const std::string detail = page().eval("views.bench()");
    CHECK(detail.find("data-act=\"bench-close\"") != std::string::npos);
    CHECK(detail.find("read B") != std::string::npos);
    CHECK(detail.find("1 of 2 followed") != std::string::npos);
    CHECK(detail.find("failed") != std::string::npos);
    CHECK(detail.find("hit the limit") != std::string::npos);
    // A reply the runner stopped for going round in circles says that, and
    // not that it ran out of room.
    CHECK(detail.find("<span class=\"part\">#5</span><span class=\"part\">no answer</span><span class=\"part\">looped</span>")
          != std::string::npos);
    CHECK(detail.find("&plusmn;") != std::string::npos);
    CHECK(detail.find("31 of 50") != std::string::npos);
    CHECK(detail.find("HTTP 503: busy") != std::string::npos);   // why a benchmark is missing
    CHECK(detail.find("3 cut off") != std::string::npos);        // answers that ran out of room
    // What it ran on and with.
    CHECK(detail.find("<span>Backend</span><span>Vulkan</span>") != std::string::npos);
    CHECK(detail.find("<span>Writing</span><span>38.1 tok/s</span>") != std::string::npos);
    CHECK(detail.find("data-act=\"bench-post\"") != std::string::npos);
    page().eval("state.bench.open = null; state.bench.adding = false");

    // Posting: exactly what goes, where it goes, and then where it went.
    const std::string posting = "posting: { schema: 1, suite: 'crucible-bench-1', size: 'quick',"
                                " model: { file: 'r1.gguf', sha256: 'ab', repo: 'someone/r1-GGUF' },"
                                " benchmarks: { gsm8k: { n: 50, correct: 44 } } }, public: true";
    for (const std::string& modal : {
             std::string("{ kind: 'bench-post', id: 'r1', posting: null, repo: 'mattsaund/crucible-bench', gh: false }"),
             std::string("{ kind: 'bench-post', id: 'r1', ") + posting + ", repo: 'mattsaund/crucible-bench', gh: true }",
             std::string("{ kind: 'bench-post', id: 'r1', ") + posting + ", repo: 'mattsaund/crucible-bench', gh: true,"
                 " error: 'GitHub said no' }",
             std::string("{ kind: 'bench-post', id: 'r1', ") + posting + ", repo: 'mattsaund/crucible-bench', gh: true,"
                 " posted: true, url: 'https://github.com/mattsaund/crucible-bench/issues/1' }"}) {
        CHECK_EQ(drawn("modalView(" + modal + ")"), "ok");
    }
    const std::string ready = page().eval("modalView({ kind: 'bench-post', id: 'r1', " + posting
                                          + ", repo: 'mattsaund/crucible-bench', gh: true })");
    CHECK(ready.find("crucible-bench-1") != std::string::npos);
    CHECK(ready.find("someone/r1-GGUF") != std::string::npos);
    CHECK(ready.find("Not on Hugging Face") == std::string::npos);
    CHECK_EQ(page().eval("/data-act=\"bench-post-go\"\\s+>/.test(modalView({ kind: 'bench-post', id: 'r1', " + posting
                         + ", repo: 'mattsaund/crucible-bench', gh: true }))"), std::string("true"));
    CHECK(page().eval("modalView({ kind: 'bench-post', id: 'r1', " + posting + ", repo: 'mattsaund/crucible-bench', gh: true,"
                      " posted: true, url: 'https://github.com/mattsaund/crucible-bench/issues/1' })")
              .find("issues/1") != std::string::npos);
    // A model file Hugging Face does not have publicly is not posted: the
    // dialog says so in a word or two, and Post stays off.
    const std::string unknown = "{ kind: 'bench-post', id: 'r1', posting: { schema: 1, model: { file: 'mine.gguf' } },"
                                " public: false, repo: 'mattsaund/crucible-bench', gh: true }";
    CHECK_EQ(drawn("modalView(" + unknown + ")"), "ok");
    CHECK(page().eval("modalView(" + unknown + ")").find("Not on Hugging Face") != std::string::npos);
    CHECK_EQ(page().eval("/data-act=\"bench-post-go\"\\s+disabled/.test(modalView(" + unknown + "))"), std::string("true"));
    const std::string offline = "{ kind: 'bench-post', id: 'r1', posting: { schema: 1, model: { file: 'mine.gguf' } },"
                                " public: false, offline: true, repo: 'mattsaund/crucible-bench', gh: false }";
    CHECK(page().eval("modalView(" + offline + ")").find("Hugging Face unreachable") != std::string::npos);
    CHECK_EQ(page().eval("/data-act=\"bench-post-go\"\\s+disabled/.test(modalView(" + offline + "))"), std::string("true"));
    // Nor a model made here, which nobody is asked about.
    const std::string made = "{ kind: 'bench-post', id: 'r1', posting: { schema: 1, model: { file: 'kitchen.gguf' } },"
                             " public: false, made: 'fine-tune', repo: 'mattsaund/crucible-bench', gh: false }";
    CHECK_EQ(drawn("modalView(" + made + ")"), "ok");
    CHECK(page().eval("modalView(" + made + ")").find("Not public") != std::string::npos);
    CHECK_EQ(page().eval("/data-act=\"bench-post-go\"\\s+disabled/.test(modalView(" + made + "))"), std::string("true"));

    // And it is a tab like the others, a key away.
    CHECK(page().eval("topView()").find("data-view=\"bench\"") != std::string::npos);
    page().eval("state.bench.results = null; state.bench.board = null; state.bench.picked = {}; state.models = window.__modelsWas");
}

/// The board as Crucible reads it: gpt-oss posted twice, quick and then full;
/// LFM2.5, whose file is on this machine; a result of one skill; and two full
/// of markup, one with a repository the Models tab could open. Beside it,
/// what this machine kept: a fine-tune made here, a run that is on the board
/// already, and a run stopped before it finished anything.
const char* const kBoardState = R"JS(
window.__skillsAt = function (v) {
  return { knowledge: v, reasoning: v, math: v, code: v, instructions: v, commonsense: v, truthfulness: v };
};
window.__entry = function (id, repo, file, size, v, more) {
  return Object.assign({ id: id, schema: 1, suite: 'crucible-bench-1', size: size, date: '2026-10-26',
    crucible: '0.9.5', llama: 'b11846',
    model: { file: file, repo: repo, sha256: file + '-sha', bytes: 1246255456, params: 1170340608, quant: 'Q8_0', arch: 'lfm2' },
    settings: { context: 20480, max_tokens: 16384, temperature: 0, effort: 'default' },
    hardware: { backend: 'CUDA', gpu_count: 1, memory_gb: 16.7 },
    benchmarks: { arc: { n: 50, correct: Math.round(v * 50) } }, skills: __skillsAt(v), overall: v,
    speed: { gen_tps: 255.9, prompt_tps: 23313 }, seconds: 766,
    posted: { user: 'poster' + id, issue: id, at: '2026-10-26T16:07:10Z' } }, more || {});
};
window.__modelsWas = state.models;
state.models = { directory: '/m', display: '/m', models: [
  { name: 'LFM2.5-1.2B-Instruct-Q8_0.gguf', path: '/m/LFM2.5-1.2B-Instruct-Q8_0.gguf', bytes: 1246255456, format: 'gguf' },
  { name: 'kitchen-Q4_K_M.gguf', path: '/m/kitchen-Q4_K_M.gguf', bytes: 7e8, format: 'gguf' }] };
state.bench.board = { offline: false, entries: [
  __entry(2, 'ggml-org/gpt-oss-20b-GGUF', 'gpt-oss-20b-MXFP4.gguf', 'quick', 0.81),
  __entry(3, 'ggml-org/gpt-oss-20b-GGUF', 'gpt-oss-20b-MXFP4.gguf', 'full', 0.74),
  __entry(1, 'lmstudio-community/LFM2.5-1.2B-Instruct-GGUF', 'LFM2.5-1.2B-Instruct-Q8_0.gguf', 'quick', 0.62),
  __entry(6, 'evil/ok-GGUF', '<img src=y onerror=alert(3)>.gguf', 'quick', 0.55),
  __entry(5, 'evil/<b>x</b>', '<img src=x onerror=alert(1)>.gguf', 'quick', 0.5, {
    hardware: { backend: '<i>CUDA</i>', gpu_count: 1 }, crucible: '<s>0.9.5</s>', llama: '<em>b1</em>',
    settings: { context: 20480, max_tokens: 16384, temperature: 0, effort: '<u>high</u>' },
    speed: { gen_tps: '<b>9</b>' }, posted: { user: '<script>alert(2)</script>' } }),
  __entry(4, 'someone/partial-GGUF', 'partial.gguf', 'quick', 0.9, { skills: { reasoning: 0.9 }, overall: 0.9 })] };
state.bench.board.entries[4].model.quant = '<q>Q8</q>';
state.bench.board.entries[4].model.arch = '<a href=x>';
state.bench.results = { results: [
  Object.assign(__entry('mine-1', '', 'kitchen-Q4_K_M.gguf', 'quick', 0.7),
                { posted: null, made: 'fine-tune', path: '/m/kitchen-Q4_K_M.gguf' }),
  Object.assign(__entry('mine-2', '', 'LFM2.5-1.2B-Instruct-Q8_0.gguf', 'quick', 0.62), { posted: null }),
  Object.assign(__entry('mine-3', '', 'stopped.gguf', 'quick', 0), { posted: null, benchmarks: {}, skills: {},
                                                                    overall: null, stopped: true })] };
state.bench.compare = [];
state.bench.seeded = false;
'ok'
)JS";

TEST(the_bench_tab_opens_on_the_board) {
    CHECK_EQ(page().eval(kBoardState), "ok");
    CHECK_EQ(drawn("views.bench()"), "ok");
    const std::string home = page().eval("views.bench()");
    // The board first, with the way to add a benchmark in the corner and
    // nothing of a run's setup.
    CHECK(home.find("data-act=\"bench-add\"") != std::string::npos);
    CHECK(home.find("data-act=\"bench-start\"") == std::string::npos);
    CHECK(home.find("TOP MODELS") != std::string::npos);
    CHECK(home.find("COMPARE") != std::string::npos);
    CHECK(home.find("RESULTS") != std::string::npos);
    // Each of the best with its maker's logo, or the square that waits for one.
    CHECK(home.find("class=\"order-row\">\n          <span class=\"order-n\">1</span>\n          <span class=\"logo\"") != std::string::npos
          || home.find("<img class=\"logo") != std::string::npos);

    // The best models, each once and by its widest run of every skill: the
    // full gpt-oss run, not its better quick one, and nothing of one skill
    // or from a repository the Models tab could not open.
    CHECK_EQ(page().eval("benchBest(benchEntries()).map(function (b) { return b.entry.id; }).join(' ')"),
             std::string("3 1 6"));
    CHECK(home.find("<span class=\"order-n\">1</span>") != std::string::npos);
    CHECK(home.find("<span class=\"bench-overall\">74.0</span>") != std::string::npos);
    // Sizes as people say them: 999,885,952 weights make a 1B model.
    CHECK_EQ(page().eval("[paramsLabel(0.999885952), paramsLabel(0.6), paramsLabel(1.17034), paramsLabel(0.00026)].join(' ')"),
             std::string("1B 600M 1.2B 260K"));
    // One not here is a click from its download; one here says so.
    CHECK(home.find("data-act=\"bench-get\" data-id=\"3\"") != std::string::npos);
    CHECK(home.find("data-act=\"bench-get\" data-id=\"1\"") == std::string::npos);
    CHECK(home.find("<span class=\"status here\">here</span>") != std::string::npos);

    // Every result to browse, this machine's among them: the board's order,
    // a run already on the board once, and nothing of a run that finished
    // nothing.
    CHECK_EQ(page().eval("benchDirectory().map(function (x) { return x.key; }).join(' ')"),
             std::string("board-2 board-3 mine-1 board-1 board-6 board-5 board-4"));
    CHECK_EQ(page().eval("/data-act=\"bench-detail\"\\s+data-id=\"mine-1\"/.test(views.bench())"), std::string("true"));
    CHECK(home.find("data-act=\"bench-compare\" data-id=\"mine-1\"") != std::string::npos);
    CHECK(home.find("<td>you</td>") != std::string::npos);
    CHECK(home.find("<span class=\"status\">fine-tune</span>") != std::string::npos);
    CHECK(home.find("data-id=\"mine-2\"") == std::string::npos);
    CHECK(home.find("data-id=\"mine-3\"") == std::string::npos);
    CHECK(home.find("6 results") != std::string::npos);

    // What other people posted is text, never markup, wherever it is drawn.
    for (const char* raw : {"<img src=", "<script", "<b>x", "<i>CUDA", "<q>", "<a href=x"}) {
        CHECK(home.find(raw) == std::string::npos);
    }
    CHECK(home.find("&lt;img src=y onerror=alert(3)&gt;") != std::string::npos);   // a top model's name
    CHECK(home.find("&lt;script&gt;alert(2)&lt;/script&gt;") != std::string::npos);   // who posted it

    // Searched by any of its names, by who posted it, or "you".
    for (const auto& [query, wanted] : std::vector<std::pair<std::string, std::string>>{
             {"you", "mine-1"}, {"poster3", "board-3"}, {"ggml-org", "board-2 board-3"}, {"LFM2.5", "board-1"}}) {
        CHECK_EQ(page().eval("(function () { var q = " + lit(query) + "; return benchDirectory().filter(function (x) {"
                             " return benchSought(x).includes(q.toLowerCase()); }).map(function (x) { return x.key; }).join(' '); })()"),
                 wanted);
    }
    page().eval("state.bench.boardQuery = 'nothing like it'");
    CHECK(page().eval("views.bench()").find("Nothing matches.") != std::string::npos);
    page().eval("state.bench.boardQuery = ''");

    // Offline: the directory says so in a word, and what is kept here still shows.
    page().eval("window.__boardWas = state.bench.board; state.bench.board = { entries: [], offline: true }");
    CHECK_EQ(drawn("views.bench()"), "ok");
    const std::string offline = page().eval("views.bench()");
    CHECK(offline.find("<span class=\"status\">offline</span>") != std::string::npos);
    CHECK(offline.find("data-id=\"mine-1\"") != std::string::npos);
    CHECK(offline.find("TOP MODELS") == std::string::npos);
    page().eval("window.__resultsWas = state.bench.results; state.bench.results = { results: [] }");
    CHECK(page().eval("views.bench()").find("Board offline.") != std::string::npos);
    page().eval("state.bench.results = __resultsWas; state.bench.board = Object.assign({}, __boardWas, { offline: true })");
    CHECK(page().eval("views.bench()").find("offline copy") != std::string::npos);
    page().eval("state.bench.board = __boardWas");

    // The chart from the start: the board's best three, once.
    page().eval("var was = render; render = function () {}; benchSeed(); render = was");
    CHECK_EQ(page().eval("state.bench.compare.map(function (c) { return c.key; }).join(' ')"),
             std::string("board-3 board-1 board-6"));
    page().eval("state.bench.compare = []; benchSeed()");
    CHECK_EQ(page().eval("state.bench.compare.length"), std::string("0"));

    // A board entry opened: its benchmarks, what it ran on and with, the
    // chart, and its download; every string of it text.
    page().eval("actions['bench-open-board']({ dataset: { id: '3' } })");
    CHECK_EQ(page().eval("state.bench.open.board"), std::string("true"));
    CHECK_EQ(drawn("views.bench()"), "ok");
    const std::string entry = page().eval("views.bench()");
    CHECK(entry.find("data-act=\"bench-close\"") != std::string::npos);
    CHECK(entry.find("<span class=\"caption\">REPO</span> ggml-org/gpt-oss-20b-GGUF") != std::string::npos);
    CHECK(entry.find("37 of 50") != std::string::npos);
    CHECK(entry.find("<svg class=\"radar\"") != std::string::npos);
    CHECK(entry.find("<span>GPU memory</span><span>16.7 GB</span>") != std::string::npos);
    CHECK(entry.find("<span>Context</span><span>20480 tokens</span>") != std::string::npos);
    CHECK(entry.find("<span>Took</span><span>13 min</span>") != std::string::npos);
    CHECK(entry.find("data-act=\"bench-get\" data-id=\"3\"") != std::string::npos);
    CHECK(entry.find("data-act=\"bench-post\"") == std::string::npos);
    page().eval("actions['bench-open-board']({ dataset: { id: '5' } })");
    CHECK_EQ(drawn("views.bench()"), "ok");
    const std::string evil = page().eval("views.bench()");
    for (const char* raw : {"<img src=", "<script", "<b>", "<i>", "<s>", "<em>", "<u>", "<q>", "<a href"}) {
        CHECK(evil.find(raw) == std::string::npos);
    }
    CHECK(evil.find("&lt;i&gt;CUDA&lt;/i&gt;") != std::string::npos);
    CHECK(evil.find("&lt;u&gt;high&lt;/u&gt;") != std::string::npos);
    CHECK(evil.find("<span>Writing</span>") == std::string::npos);   // a speed that is not a number
    CHECK(evil.find("data-act=\"bench-get\"") == std::string::npos);  // no repository to open
    page().eval("actions['bench-close']()");
    CHECK(page().eval("views.bench()").find("TOP MODELS") != std::string::npos);

    // This machine's fine-tune is no file the board takes, and its post
    // control says so rather than offering a post that would be refused.
    page().eval("actions['bench-add']()");
    const std::string mine = page().eval("views.bench()");
    CHECK(mine.find("<button class=\"action small\" disabled>Not public</button>") != std::string::npos);
    CHECK(mine.find("data-act=\"bench-post\" data-id=\"mine-1\"") == std::string::npos);
    CHECK(mine.find("data-act=\"bench-post\" data-id=\"mine-2\"") != std::string::npos);
    page().eval("actions['bench-home'](); state.bench.results = null; state.bench.board = null; state.bench.compare = [];"
                " state.models = window.__modelsWas");
}

TEST(the_page_after_is_asked_for_in_the_format_searched) {
    CHECK_EQ(page().eval("(function () {"
                         "  const m = market(), was = [m.format, m.results, m.next, m.asked, m.error], callWas = call;"
                         "  const asked = []; let refuse = null;"
                         "  call = function (method, params) { asked.push(method + ' ' + JSON.stringify(params));"
                         "    return { then: function () { return this; }, catch: function (f) { refuse = f; return this; },"
                         "             finally: function () { return this; } }; };"
                         "  m.format = 'litert'; m.results = []; m.next = 'after'; m.more = false; m.error = '';"
                         "  actions['market-more']({});"
                         // A search begun since is not told what went wrong with the last one's page.
                         "  m.asked += 1; refuse({ message: 'too late' });"
                         "  const said = asked.join() + ' [' + m.error + ']';"
                         "  call = callWas; m.more = false;"
                         "  [m.format, m.results, m.next, m.asked, m.error] = was;"
                         "  return said; })()"),
             std::string("market.search {\"next\":\"after\",\"format\":\"litert\",\"sort\":\"best\"} []"));
}

TEST(a_board_entry_downloads_through_the_models_tab) {
    CHECK_EQ(page().eval(kBoardState), "ok");
    // Download goes to the Models tab, searching for the repository and open
    // on it: the tab's own download, not a second one.
    page().eval("window.__asked = []; window.__callWas = call;"
                "call = function (method, params) { __asked.push(method + ' ' + JSON.stringify(params || {}));"
                "  return new Promise(function () {}); };"
                "actions['bench-get']({ dataset: { id: '3' } }); call = __callWas");
    CHECK_EQ(page().eval("state.view"), std::string("models"));
    CHECK_EQ(page().eval("market().query + ' ' + market().format + ' ' + market().selected"),
             std::string("ggml-org/gpt-oss-20b-GGUF gguf ggml-org/gpt-oss-20b-GGUF"));
    CHECK(page().eval("__asked.join('\\n')").find("market.search {\"query\":\"ggml-org/gpt-oss-20b-GGUF\"") != std::string::npos);
    CHECK(page().eval("__asked.join('\\n')").find("market.model {\"id\":\"ggml-org/gpt-oss-20b-GGUF\"") != std::string::npos);
    // With the file the result was of chosen, not the suggestion.
    page().eval("call = function (method) { return Promise.resolve(method === 'market.model'"
                "  ? { id: 'ggml-org/gpt-oss-20b-GGUF', format: 'gguf', options: ["
                "      { name: 'Q4_K_M', repo: 'ggml-org/gpt-oss-20b-GGUF', names: ['gpt-oss-20b-Q4_K_M.gguf'], recommended: true },"
                "      { name: 'MXFP4', repo: 'ggml-org/gpt-oss-20b-GGUF', names: ['gpt-oss-20b-MXFP4.gguf'] }] }"
                "  : method === 'market.readme' ? { text: '' } : { listings: [], next: '' }); };"
                "marketOpen('ggml-org/gpt-oss-20b-GGUF', 'gpt-oss-20b-MXFP4.gguf'); call = __callWas");
    CHECK_EQ(page().eval("market().option"), std::string("MXFP4"));
    page().eval("call = function (method) { return Promise.resolve(method === 'market.model'"
                "  ? { id: 'a/b', format: 'gguf', options: [{ name: 'Q4_K_M', repo: 'a/b', names: ['b-Q4_K_M.gguf'], recommended: true }] }"
                "  : { text: '' }); }; marketOpen('a/b'); call = __callWas");
    CHECK_EQ(page().eval("market().option"), std::string("Q4_K_M"));
    page().eval("state.view = 'chat'; market().selected = ''; market().detail = null; market().query = '';"
                " market().results = null; state.bench.results = null; state.bench.board = null;"
                " state.bench.compare = []; state.models = window.__modelsWas");
}

TEST(a_model_made_in_create_is_benched_against_its_base) {
    // A fine-tune of unsloth/Llama-3.2-1B at Q4_K_M. Here are GGUFs the
    // Models tab downloaded from repositories made of it, one named the way a
    // converter that puts the author first names it; one at its quantization
    // that is only named for it; and others of other models.
    const std::string fixture =
        "window.__recipesWas = state.recipes; window.__modelsWas2 = state.models;"
        "state.models = { directory: '/m', display: '/m', models: ["
        "  { name: 'kitchen-physicist-Q4_K_M.gguf', path: '/m/kitchen-physicist-Q4_K_M.gguf', bytes: 9e8, format: 'gguf' },"
        "  { name: 'unsloth/Llama-3.2-1B-GGUF/Llama-3.2-1B-Q8_0.gguf', path: '/m/u/Llama-3.2-1B-Q8_0.gguf', bytes: 1.3e9, format: 'gguf' },"
        "  { name: 'bartowski/unsloth_Llama-3.2-1B-GGUF/unsloth_Llama-3.2-1B-Q4_K_M.gguf',"
        "    path: '/m/b/unsloth_Llama-3.2-1B-Q4_K_M.gguf', bytes: 8e8, format: 'gguf' },"
        "  { name: 'Llama-3.2-1B-Q4_K_M.gguf', path: '/m/Llama-3.2-1B-Q4_K_M.gguf', bytes: 8e8, format: 'gguf' },"
        "  { name: 'Llama-3.2-1B-Instruct-Q4_K_M.gguf', path: '/m/Llama-3.2-1B-Instruct-Q4_K_M.gguf', bytes: 8e8, format: 'gguf' },"
        "  { name: 'x/Llama-3.2-1B-abliterated-GGUF/Llama-3.2-1B-abliterated-Q4_K_M.gguf',"
        "    path: '/m/x/Llama-3.2-1B-abliterated-Q4_K_M.gguf', bytes: 8e8, format: 'gguf' }] };"
        "state.recipes = { memory: 6e9, recipes: [aRecipe('finished', { trained_path: '/m/kitchen-physicist-Q4_K_M.gguf',"
        "  trained_there: true })] };"
        "state.open.recipe = 'kitchen-finished'; 'ok'";
    CHECK_EQ(page().eval(fixture), "ok");
    CHECK_EQ(drawn("views.create()"), "ok");
    // A download of its base at its own quantization first.
    CHECK_EQ(page().eval("baseGguf(state.recipes.recipes[0])"), std::string("/m/b/unsloth_Llama-3.2-1B-Q4_K_M.gguf"));
    CHECK(page().eval("views.create()").find("data-act=\"recipe-bench\" data-id=\"kitchen-finished\">Bench vs base")
          != std::string::npos);
    // Then one at another, before a file that is only named for it.
    page().eval("state.models.models.splice(2, 1)");
    CHECK_EQ(page().eval("baseGguf(state.recipes.recipes[0])"), std::string("/m/u/Llama-3.2-1B-Q8_0.gguf"));
    // An imatrix's repository is one of them too, at its own quantization.
    page().eval("state.models.models.push({ name: 'mradermacher/Llama-3.2-1B-i1-GGUF/Llama-3.2-1B.i1-Q4_K_M.gguf',"
                "  path: '/m/r/Llama-3.2-1B.i1-Q4_K_M.gguf', bytes: 8e8, format: 'gguf' })");
    CHECK_EQ(page().eval("baseGguf(state.recipes.recipes[0])"), std::string("/m/r/Llama-3.2-1B.i1-Q4_K_M.gguf"));
    page().eval("state.models.models.pop()");
    CHECK_EQ(page().eval("JSON.stringify(ggufParts('a/Big-UD-Q8_0-00001-of-00002.gguf'))"),
             std::string("{\"stem\":\"Big-UD-Q8_0\",\"model\":\"Big\",\"quant\":\"UD-Q8_0\"}"));

    // Pressed: both run at the size and effort set on Bench, on its add
    // screen, with the run under way.
    page().eval("window.__asked = []; window.__callWas = call;"
                "call = function (method, params) { __asked.push([method, params]);"
                "  return method === 'bench.start' ? new Promise(function () {}) : Promise.reject(new Error('not here')); };"
                "state.bench.size = 'standard'; state.bench.effort = 'low';"
                "actions['recipe-bench']({ dataset: { id: 'kitchen-finished' } }); call = __callWas");
    CHECK_EQ(page().eval("state.view + ' ' + state.bench.adding"), std::string("bench true"));
    CHECK_EQ(page().eval("JSON.stringify(__asked.filter(function (a) { return a[0] === 'bench.start'; })[0][1])"),
             std::string("{\"models\":[{\"path\":\"/m/kitchen-physicist-Q4_K_M.gguf\",\"name\":\"kitchen-physicist-Q4_K_M.gguf\"},"
                         "{\"path\":\"/m/u/Llama-3.2-1B-Q8_0.gguf\",\"name\":\"Llama-3.2-1B-Q8_0.gguf\"}],"
                         "\"size\":\"standard\",\"effort\":\"low\",\"benchmarks\":[\"mmlu_pro\",\"arc\",\"gsm8k\",\"math500\","
                         "\"humaneval\",\"mbpp\",\"ifeval\",\"hellaswag\",\"truthfulqa\"]}"));
    CHECK_EQ(page().eval("Object.keys(state.bench.picked).join(' ')"),
             std::string("/m/kitchen-physicist-Q4_K_M.gguf /m/u/Llama-3.2-1B-Q8_0.gguf"));

    // When the run ends, the two go on the chart in place of what was there.
    page().eval("state.bench.compare = [{ key: 'board-9', color: '#3987e5', entry: {}, board: true }];"
                "window.__benchHook = onSnapshot.find(function (job) { return String(job).indexOf('benchWasRunning') >= 0; });"
                "window.__versusResult = function (id, path) { return { id: id, size: 'standard', path: path,"
                "  model: { file: path.split('/').pop() }, benchmarks: { arc: { n: 200, correct: 150 } }, skills: { reasoning: 0.75 } }; };"
                "call = function (method) { return method === 'bench.results' ? Promise.resolve({ results: ["
                "  __versusResult('v-1', '/m/u/Llama-3.2-1B-Q8_0.gguf'), __versusResult('v-0', '/m/kitchen-physicist-Q4_K_M.gguf'),"
                "  __versusResult('old-0', '/m/old.gguf')] }) : Promise.reject(new Error('no')); };"
                "window.__renderWas = render; render = function () {};"
                "window.__snapshotWas = state.snapshot;"
                "state.snapshot = Object.assign({}, __snapshotWas, { bench: { running: true, models: [] } }); __benchHook();"
                "state.snapshot = Object.assign({}, __snapshotWas, { bench: { running: false, models: ["
                "  { path: '/m/kitchen-physicist-Q4_K_M.gguf', result: 'v-0' }, { path: '/m/u/Llama-3.2-1B-Q8_0.gguf', result: 'v-1' }] } });"
                "__benchHook(); 'ok'");
    CHECK_EQ(page().eval("state.bench.compare.map(function (c) { return c.key; }).join(' ')"), std::string("v-0 v-1"));
    CHECK_EQ(page().eval("String(state.bench.versus)"), std::string("null"));
    page().eval("call = __callWas; render = __renderWas; state.snapshot = __snapshotWas");

    // With nothing downloaded from it, the file named for it; never a file
    // of another model, nor one made here.
    page().eval("state.view = 'create'; state.models.models.splice(1, 1)");
    CHECK_EQ(page().eval("baseGguf(state.recipes.recipes[0])"), std::string("/m/Llama-3.2-1B-Q4_K_M.gguf"));
    page().eval("state.models.models.splice(1, 1)");
    CHECK_EQ(page().eval("baseGguf(state.recipes.recipes[0])"), std::string(""));

    // Without a GGUF of the base here, the Models tab looks for one.
    page().eval("state.models.models = state.models.models.slice(0, 1)");
    CHECK(page().eval("views.create()").find("data-act=\"recipe-base\" data-id=\"kitchen-finished\"") != std::string::npos);
    page().eval("call = function () { return new Promise(function () {}); };"
                "actions['recipe-base']({ dataset: { id: 'kitchen-finished' } }); call = __callWas");
    CHECK_EQ(page().eval("state.view + ' ' + market().query"), std::string("models Llama-3.2-1B"));

    // A condensed copy is benched against the file it was condensed from; an
    // export that is not a GGUF is no model Bench can run.
    page().eval("state.models.models.push({ name: 'flint-Q6_K.gguf', path: '/m/flint-Q6_K.gguf', bytes: 3e10, format: 'gguf' });"
                "state.recipes = { memory: 6e9, recipes: [aRecipe('finished', { id: 'flint-q4', method: 'condense',"
                "  base: { source: 'local', id: '/m/flint-Q6_K.gguf', path: '/m/flint-Q6_K.gguf', label: 'flint-Q6_K.gguf',"
                "    bytes: 3e10 },"
                "  trained_path: '/m/flint Q4_K_M.gguf', trained_there: true, data: [], source_quantization: 'Q6_K' }),"
                "  aRecipe('finished', { id: 'mlx-one', format: 'mlx', trained_path: '/m/mlx-one', trained_there: true })] };"
                "state.open.recipe = 'flint-q4'");
    CHECK_EQ(drawn("views.create()"), "ok");
    CHECK(page().eval("views.create()").find("data-act=\"recipe-bench\" data-id=\"flint-q4\"") != std::string::npos);
    CHECK_EQ(page().eval("baseGguf(state.recipes.recipes[0])"), std::string("/m/flint-Q6_K.gguf"));
    // Moved within the folder it is the same file, by its name and size, and
    // never another quantization of the same model, which is no base of it.
    page().eval("state.models.models = state.models.models.filter(function (m) { return m.name !== 'flint-Q6_K.gguf'; });"
                "state.models.models.push({ name: 'flint-Q8_0.gguf', path: '/m/flint-Q8_0.gguf', bytes: 3.5e10, format: 'gguf' },"
                "  { name: 'old/flint-Q6_K.gguf', path: '/m/old/flint-Q6_K.gguf', bytes: 3e10, format: 'gguf' })");
    CHECK_EQ(page().eval("baseGguf(state.recipes.recipes[0])"), std::string("/m/old/flint-Q6_K.gguf"));
    page().eval("state.models.models[state.models.models.length - 1].bytes = 2e10");
    CHECK_EQ(page().eval("baseGguf(state.recipes.recipes[0])"), std::string(""));
    CHECK(page().eval("views.create()").find("data-act=\"recipe-base\" data-id=\"flint-q4\"") != std::string::npos);
    page().eval("state.open.recipe = 'mlx-one'");
    CHECK(page().eval("views.create()").find("recipe-bench") == std::string::npos);
    CHECK(page().eval("views.create()").find("recipe-base") == std::string::npos);

    page().eval("state.view = 'chat'; state.open.recipe = null; state.recipes = __recipesWas; state.models = __modelsWas2;"
                " state.bench.adding = false; state.bench.picked = {}; state.bench.size = 'quick'; state.bench.effort = '';"
                " state.bench.compare = []; state.bench.results = null; state.bench.board = null; state.error = '';"
                " market().query = ''; market().results = null");
}

TEST(no_two_page_scripts_define_the_same_name) {
    // Every script on the page shares one scope, so a function a later file
    // declares replaces an earlier one of the same name without a word:
    // models.js's ago(iso) blanked every "Started" in Create for a release.
    // Crucible's own scripts only; the vendored ones are minified.
    std::map<std::string, int> seen;
    std::vector<std::string>   twice;
    for (const std::string& script : page_scripts()) {
        if (script.find("SPDX-License-Identifier: MIT") == std::string::npos) {
            continue;
        }
        std::size_t start = 0;
        while (start < script.size()) {
            std::size_t end = script.find('\n', start);
            if (end == std::string::npos) {
                end = script.size();
            }
            std::string line = script.substr(start, end - start);
            start = end + 1;
            for (const char* lead : {"async function ", "function ", "const ", "let ", "class "}) {
                if (line.rfind(lead, 0) != 0) {
                    continue;
                }
                std::string name;
                for (std::size_t i = std::strlen(lead); i < line.size(); ++i) {
                    const char c = line[i];
                    if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '_' && c != '$') {
                        break;
                    }
                    name += c;
                }
                if (!name.empty() && ++seen[name] == 2) {
                    twice.push_back(name);
                }
                break;
            }
        }
    }
    for (const std::string& name : twice) {
        std::printf("      defined twice: %s\n", name.c_str());
    }
    CHECK(twice.empty());
    // And it looked: names from the first script and the last.
    CHECK(seen.count("render") == 1);
    CHECK(seen.count("benchSkills") == 1);
    CHECK(seen.size() > 200);
}

TEST(the_page_puts_back_the_turns_it_was_sent_as_stubs) {
    // A push with every turn whole, then one with the first as a stub: the
    // page puts the kept turn back.
    CHECK_EQ(page().eval(R"JS((function () {
      var was = state.snapshot, keepRender = render; render = function () {};
      var one = { prompt: 'a', reply: 'b', streaming: false, rev: 5 };
      window.crucibleSnapshot(Object.assign({}, was, { turns: [one] }));
      window.crucibleSnapshot(Object.assign({}, was, { turns: [{ rev: 5, stub: true },
        { prompt: 'c', reply: 'd', streaming: true, rev: 6 }] }));
      var out = state.snapshot.turns.map(function (t) { return t.prompt; }).join(',');
      state.snapshot = was; render = keepRender;
      return out; })())JS"), std::string("a,c"));

    // A stub for a turn the page never had: the transcript stays as it was,
    // and the window is asked to send every turn whole, once while it has
    // not answered, a reply's next piece missed beside it. No snapshot is
    // fetched: the pushes after it were sent from what it did not have. The
    // push that follows the asking, every turn whole, is put together.
    CHECK_EQ(page().eval(R"JS((function () {
      var was = state.snapshot, keepRender = render, keepCall = call, asked = [];
      render = function () {};
      call = function (method) { asked.push(method); return new Promise(function () {}); };
      window.crucibleSnapshot(Object.assign({}, was, { turns: [{ prompt: 'x', reply: 'y', rev: 40 }] }));
      window.crucibleSnapshot(Object.assign({}, was, { turns: [{ rev: 99, stub: true }] }));
      window.crucibleSnapshot(Object.assign({}, was, { turns: [{ rev: 100, from: 99, reply_add: 'z' }] }));
      var out = state.snapshot.turns.map(function (t) { return t.prompt; }).join(',') + '|'
              + asked.filter(function (m) { return m === 'page.resend' || m === 'snapshot'; }).join(',');
      window.crucibleSnapshot(Object.assign({}, was, { turns: [{ prompt: 'w', reply: 'v', rev: 101 }] }));
      out += '|' + state.snapshot.turns.map(function (t) { return t.prompt; }).join(',');
      resending = false;
      state.snapshot = was; render = keepRender; call = keepCall;
      return out; })())JS"), std::string("x|page.resend|w"));

    // The snapshot the page starts from keeps its turns as it comes, so the
    // first push, naming them, is put together rather than missed.
    page().eval(R"JS((function () {
      window.__kept = { call: call, render: render, snapshot: state.snapshot };
      render = function () {};
      call = function () { return Promise.resolve({ turns: [{ prompt: 'p', reply: 'q', rev: 61 }] }); };
      turnsByRev.clear();
      firstSnapshot();
    })())JS");
    // Read in an evaluation of its own, once the snapshot has come.
    CHECK_EQ(page().eval(R"JS((function () {
      var k = window.__kept, asked = [];
      call = function (method) { asked.push(method); return new Promise(function () {}); };
      window.crucibleSnapshot(Object.assign({}, k.snapshot, { turns: [{ rev: 61, stub: true }] }));
      var out = state.snapshot.turns.map(function (t) { return t.prompt; }).join(',') + '|'
              + (asked.indexOf('page.resend') >= 0);
      resending = false;
      state.snapshot = k.snapshot; render = k.render; call = k.call;
      return out; })())JS"), std::string("p|false"));

    // A finished turn already on screen is drawn as an empty stub with its
    // signature; one that is not, whole.
    CHECK_EQ(page().eval(R"JS((function () {
      var turns = [{ prompt: 'q', reply: 'r', streaming: false, rev: 7, actions: [] }];
      var whole = turnsView(turns, 0);
      var sig = /data-sig="([^"]*)"/.exec(whole)[1];
      turnsShown.transcript.add('t0|' + sig.replace(/&#39;/g, "'").replace(/&quot;/g, '"').replace(/&amp;/g, '&'));
      var stub = turnsView(turns, 0);
      turnsShown.transcript.clear();
      return (whole.indexOf('data-stub') < 0) + ',' + (stub.indexOf('data-stub') >= 0) + ',' + (stub.indexOf('>r<') < 0);
    })())JS"), std::string("true,true,true"));
}

TEST(the_page_keeps_a_part_the_window_left_out_as_the_same) {
    // A benchmark run named in "same" is the one the page has; one the
    // window neither sends nor names is gone.
    CHECK_EQ(page().eval(R"JS((function () {
      var was = state.snapshot, keepRender = render, run = { running: false, models: [] };
      render = function () {};
      window.crucibleSnapshot(Object.assign({}, was, { bench: run, turns: [] }));
      var same = Object.assign({}, was, { turns: [], same: ['bench'] });
      delete same.bench;
      window.crucibleSnapshot(same);
      var kept = state.snapshot.bench === run && !('same' in state.snapshot);
      var gone = Object.assign({}, was, { turns: [] });
      delete gone.bench;
      window.crucibleSnapshot(gone);
      var out = kept + ',' + (state.snapshot.bench === undefined);
      state.snapshot = was; render = keepRender;
      return out; })())JS"),
             std::string("true,true"));
}

TEST(a_long_conversation_is_drawn_from_its_end_and_further_back_as_it_is_scrolled) {
    // Three hundred turns of two thousand characters: the newest eight are
    // drawn, and eight more once the reader scrolls up toward the first of
    // them. A conversation of a few turns is drawn whole.
    CHECK_EQ(page().eval(R"JS((function () {
      var was = state.snapshot, keepRender = render, turns = [];
      render = function () {};
      for (var i = 0; i < 300; i++) {
        turns.push({ prompt: 'q' + i, reply: 'r' + i + ' ' + new Array(2001).join('x'), streaming: false,
                     rev: 7000 + i, actions: [] });
      }
      state.snapshot = Object.assign({}, was, { turns: turns, session: 'long', busy: false });
      transcriptWindow.session = null;
      var count = function (html) { return (html.match(/<div class="turn"/g) || []).length; };
      var opened = turnsView(turns, 0);
      var first = /data-key="t(\d+)"/.exec(opened)[1];
      actions['transcript-scroll']({ scrollTop: 0, clientHeight: 600, firstElementChild: null });
      var further = turnsView(turns, 0);
      state.snapshot = Object.assign({}, was, { turns: turns.slice(0, 3), session: 'short', busy: false });
      var short = count(turnsView(state.snapshot.turns, 0));
      state.snapshot = was; render = keepRender; transcriptWindow.session = null; transcriptWindow.growing = null;
      return [count(opened), first, count(further), short].join(','); })())JS"),
             std::string("8,292,16,3"));
}

TEST(a_long_conversation_opened_again_is_drawn_from_its_end_again) {
    // Put away and opened again, it was drawn from its first turn: the scroll
    // of an empty transcript had said the reader was at the top of it.
    CHECK_EQ(page().eval(R"JS((function () {
      var was = state.snapshot, keepRender = render, turns = [];
      render = function () {};
      for (var i = 0; i < 100; i++) {
        turns.push({ prompt: 'q' + i, reply: 'r' + i + ' ' + new Array(2001).join('x'), streaming: false,
                     rev: 9000 + i, actions: [] });
      }
      var count = function () { return (views.chat().match(/<div class="turn"/g) || []).length; };
      var show = function (list) { state.snapshot = Object.assign({}, was, { turns: list, session: 'again', busy: false }); };
      transcriptWindow.session = null;
      show(turns);
      var opened = count();
      show([]);
      views.chat();
      actions['transcript-scroll']({ scrollTop: 0, clientHeight: 600, firstElementChild: null });
      show(turns);
      var again = count();
      state.snapshot = was; render = keepRender; transcriptWindow.session = null; transcriptWindow.growing = null;
      return opened + ',' + again; })())JS"),
             std::string("8,8"));
}

TEST(a_conversation_longer_than_the_turns_kept_is_not_made_again_for_each_draw) {
    // Five hundred turns on screen at once. Each draw keeps what it asked for,
    // so the next has all of it: emptied past four hundred, every push made
    // the whole conversation again.
    CHECK_EQ(page().eval(R"JS((function () {
      var was = state.snapshot, turns = [], keep = turnView, made = 0;
      turnView = function (turn) { made += 1; return '<p>' + turn.prompt + '</p>'; };
      turnCache.clear();
      for (var i = 0; i < 500; i++) turns.push({ prompt: 'q' + i, reply: 'r', streaming: false, rev: 11000 + i, actions: [] });
      state.snapshot = Object.assign({}, was, { turns: turns, session: 'five', busy: false });
      transcriptWindow.session = 'five'; transcriptWindow.from = 0; transcriptWindow.count = 500;
      var draw = function () { turnsView(turns, 0); for (var i = 0; i < afterDraw.length; i++) try { afterDraw[i](); } catch (e) {} };
      turnsShown.transcript.clear();
      draw();
      var first = made;
      turnsShown.transcript.clear();
      draw();
      turnView = keep; turnCache.clear(); state.snapshot = was; transcriptWindow.session = null;
      return first + ',' + made; })())JS"),
             std::string("500,500"));
}

TEST(a_reply_arriving_is_drawn_a_block_at_a_time) {
    // Its blocks, signed, are what markdown() makes of the same text.
    CHECK_EQ(page().eval(R"JS((function () {
      var text = '# Title\n\nSome **bold** text and $x^2$.\n\n```python\nprint(1)\n```\n\n- one\n- two\n\n'
               + '| a | b |\n|---|---|\n| 1 | 2 |\n\n---\n\nThe end';
      var streamed = streamedMarkdown(text, 'test-blocks').replace(/ data-key="b\d+" data-sig="b\d+"/g, '');
      return String(streamed === markdown(text)); })())JS"),
             std::string("true"));

    // The blocks on screen go as stubs, and the last, still arriving, whole.
    CHECK_EQ(page().eval(R"JS((function () {
      var first = streamedMarkdown('One paragraph.\n\n```js\nlet a = 1;\n```\n\nStill', 'test-blocks');
      var shown = blocksShown['test-blocks'];
      var re = /data-key="(b\d+)" data-sig="(b\d+)"/g, m;
      while ((m = re.exec(first))) shown.add(m[1] + '|' + m[2]);
      var next = streamedMarkdown('One paragraph.\n\n```js\nlet a = 1;\n```\n\nStill going', 'test-blocks');
      shown.clear();
      return [(next.match(/data-stub/g) || []).length, next.indexOf('One paragraph') < 0,
              next.indexOf('Still going') >= 0].join(','); })())JS"),
             std::string("2,true,true"));
}

TEST(a_region_on_screen_as_it_was_made_is_sent_as_its_element_alone) {
    CHECK_EQ(page().eval(R"JS((function () {
      var html = '<div id="r-test" class="list">a long list</div>';
      var whole = region('r-test', html);
      regions.get('r-test').shown = true;
      var again = region('r-test', html);
      var changed = region('r-test', '<div id="r-test" class="list">another list</div>');
      regions.delete('r-test');
      return [/^<div id="r-test" class="list" data-sig="r\d+">a long list<\/div>$/.test(whole),
              /^<div id="r-test" class="list" data-sig="r\d+" data-stub><\/div>$/.test(again),
              changed.indexOf('another list') >= 0 && changed.indexOf('data-stub') < 0].join(','); })())JS"),
             std::string("true,true,true"));
}

TEST(the_llama_cpp_versions_are_listed_with_what_each_can_do) {
    // Running, a newer one installed and chosen for the next start, one left
    // from before, and the newest published, not installed.
    const std::string listed = page().eval(R"JS((() => {
        const was = [state.runtimes, state.llama];
        state.runtimes = { loadable: true, runtimes: [], directory: '~/x', bytes: 0 };
        state.llama = { running: 'b12701', newer: 'b13100', fetching: '', said: '', error: '', passed_over: '',
          checked_at: 0, check_error: '', versions: [
            { tag: 'b13100', published: true, installed: false, bytes: 18000000, disk: 0 },
            { tag: 'b13000', installed: true, chosen: true, disk: 30000000, lacking: ['CUDA'] },
            { tag: 'b12900', installed: false, disk: 4000000 },
            { tag: 'b12701', running: true, bundled: true, installed: true, disk: 0 },
            { tag: 'b12600', published: true, installed: false, bytes: 18000000, disk: 0 } ] };
        state.settingsPage = 'runtimes';
        const out = views.settings();
        [state.runtimes, state.llama] = was;
        return out; })())JS");
    CHECK(listed.find("data-act=\"llama-install\" data-tag=\"b13100\"") != std::string::npos);
    CHECK(listed.find("data-act=\"llama-use\" data-tag=\"b13000\">Restart") != std::string::npos);
    CHECK(listed.find("next start") != std::string::npos);
    // A backend in use now that it has none of, said on its row.
    CHECK(listed.find("no CUDA") != std::string::npos);
    CHECK(listed.find("data-act=\"llama-delete\" data-tag=\"b12900\"") != std::string::npos);
    // The running one cannot be deleted, nor the one the next start loads.
    CHECK(listed.find("data-act=\"llama-delete\" data-tag=\"b12701\"") == std::string::npos);
    CHECK(listed.find("data-act=\"llama-delete\" data-tag=\"b13000\"") == std::string::npos);
    // An older one published and not installed is not offered.
    CHECK(listed.find("b12600") == std::string::npos);
    CHECK(listed.find("data-path=\"ui.runtime_updates\"") != std::string::npos);
    CHECK(listed.find("data-act=\"llama-check\"") != std::string::npos);
}

TEST(a_llama_cpp_being_fetched_says_how_far_along_it_is) {
    const std::string fetching = page().eval(R"JS((() => {
        const was = [state.runtimes, state.llama];
        state.runtimes = { loadable: true, runtimes: [], directory: '~/x', bytes: 0 };
        state.llama = { running: 'b12701', newer: 'b13100', fetching: 'b13100', said: 'downloading 4.0 MB of 18.0 MB',
          error: '', passed_over: '', checked_at: 0, check_error: '', versions: [
            { tag: 'b13100', published: true, installed: false, bytes: 18000000, disk: 0 },
            { tag: 'b12701', running: true, bundled: true, installed: true, disk: 0 } ] };
        state.settingsPage = 'runtimes';
        const out = views.settings();
        [state.runtimes, state.llama] = was;
        return out; })())JS");
    // In a word and a ring, the ring at how far the download is.
    CHECK(fetching.find(">Downloading<") != std::string::npos);
    CHECK(fetching.find("22 percent loaded") != std::string::npos);
    CHECK(fetching.find("downloading 4 MB") == std::string::npos);
    CHECK(fetching.find("data-act=\"llama-install\"") == std::string::npos);
}

TEST(the_other_runtimes_are_listed_each_with_what_can_be_done_with_it) {
    const auto runtimes = [](const std::string& runners, const std::string& gguf) {
        return page().eval(R"JS((() => {
            const was = [state.runtimes, state.llama, state.mlx, state.runners];
            const row = (id, name, more) => ({ id, name, about: `About ${name}`, page: 'https://example.com', terms: 'MIT',
              formats: ['gguf'], runs: [], needs: '', installed: '', bytes: 0, latest: '', download: 0, update: false,
              checked_at: 0, waiting: false, working: false, removing: false, said: '', part: -1, error: '', ...more });
            state.runtimes = { loadable: true, runtimes: [], directory: '~/x', bytes: 0 };
            state.llama = null; state.mlx = null;
            state.runners = { checking: false, formats: [{ id: 'gguf', name: 'GGUF', runtime: ')JS" + gguf + R"JS(' },
                                                         { id: 'safetensors', name: 'Safetensors', runtime: '' }],
              runners: [row('llama.cpp', 'llama.cpp', { built_in: true, installed: 'b12721' }), )JS" + runners + R"JS(] };
            state.settingsPage = 'runtimes';
            const out = views.settings();
            [state.runtimes, state.llama, state.mlx, state.runners] = was;
            return out; })())JS");
    };
    const std::string listed = runtimes(R"JS(
        row('smallm', 'SmaLLM', { installed: '0.8.2', latest: '0.8.3', update: true, bytes: 5000000, runs: ['gguf'] }),
        row('ollama', 'Ollama', { latest: '0.40.25', download: 1500000000 }),
        row('mistralrs', 'mistral.rs', { installed: '0.9.5', needs: 'Needs a card' }),
        row('vllm', 'vLLM', { formats: ['safetensors'], needs: 'Linux only' }),
        row('sglang', 'SGLang', { formats: ['safetensors'], needs: 'Needs g++ 15 or older' }),
        row('lmdeploy', 'LMDeploy', { formats: ['safetensors'], needs: 'Linux only' }))JS", "smallm");
    CHECK(listed.find("data-act=\"runner-install\" data-id=\"smallm\">Update to 0.8.3<") != std::string::npos);
    CHECK(listed.find("data-act=\"runner-delete\" data-id=\"smallm\"") != std::string::npos);
    CHECK(listed.find("runs GGUF") != std::string::npos);
    CHECK(listed.find("data-act=\"runner-install\" data-id=\"ollama\">Install<") != std::string::npos);
    CHECK(listed.find("1.4 GB to download") != std::string::npos);
    CHECK(listed.find("data-act=\"runner-delete\" data-id=\"ollama\"") == std::string::npos);
    // The ones that do not run here are named under what they need, with
    // nothing to press. One that is installed says it in its row.
    CHECK(listed.find("Linux only: vLLM, LMDeploy<br>Needs g++ 15 or older: SGLang<") != std::string::npos);
    CHECK(listed.find("data-id=\"vllm\"") == std::string::npos);
    CHECK(listed.find("runner-about\">Needs a card<") != std::string::npos);
    CHECK(listed.find("data-act=\"runner-delete\" data-id=\"mistralrs\"") != std::string::npos);
    // llama.cpp has a list of its own, and is in the choice of what runs GGUFs.
    CHECK(listed.find("data-id=\"llama.cpp\"") == std::string::npos);
    CHECK(listed.find("data-change=\"runner-use\" data-format=\"gguf\"") != std::string::npos);
    CHECK(listed.find("<option value=\"\">llama.cpp</option>") != std::string::npos);
    CHECK(listed.find("<option value=\"smallm\" selected>SmaLLM</option>") != std::string::npos);
    CHECK(listed.find("data-format=\"safetensors\"") == std::string::npos);

    // Under way: how far, and a way to stop it. Failed: what is said of it.
    const std::string busy = runtimes(R"JS(
        row('smallm', 'SmaLLM', { working: true, said: 'Downloading', part: 0.25 }),
        row('ollama', 'Ollama', { waiting: true }),
        row('koboldcpp', 'KoboldCpp', { installed: '1.127', removing: true }),
        row('mistralrs', 'mistral.rs', { error: 'github.com: no <answer>' }))JS", "");
    CHECK(busy.find("25 percent loaded") != std::string::npos);
    CHECK(busy.find(">Downloading<") != std::string::npos);
    CHECK(busy.find("data-act=\"runner-stop\" data-id=\"smallm\"") != std::string::npos);
    CHECK(busy.find("data-act=\"runner-install\" data-id=\"smallm\"") == std::string::npos);
    CHECK(busy.find(">Waiting<") != std::string::npos);
    CHECK(busy.find(">Deleting<") != std::string::npos);
    CHECK(busy.find("data-act=\"runner-delete\"") == std::string::npos);
    CHECK(busy.find("no &lt;answer&gt;") != std::string::npos);
    // With llama.cpp alone there is nothing to choose.
    CHECK(busy.find("runner-use") == std::string::npos);
}

TEST(mlx_is_listed_where_it_runs_with_an_update_when_there_is_one) {
    const auto runtimes = [](const std::string& mlx) {
        return page().eval(R"JS((() => {
            const was = [state.runtimes, state.llama, state.mlx];
            state.runtimes = { loadable: true, runtimes: [], directory: '~/x', bytes: 0 };
            state.llama = null;
            state.mlx = )JS" + mlx + R"JS(;
            state.settingsPage = 'runtimes';
            const out = views.settings();
            [state.runtimes, state.llama, state.mlx] = was;
            return out; })())JS");
    };
    const std::string newer = runtimes("{ present: true, here: true, mlx: '0.29.1', mlx_lm: '0.28.0',"
                                       " newest_mlx: '0.29.3', newest_mlx_lm: '0.28.2' }");
    CHECK(newer.find("mlx-lm 0.28.0") != std::string::npos);
    CHECK(newer.find("data-act=\"mlx-update\"") != std::string::npos);
    CHECK(newer.find("Update to 0.28.2") != std::string::npos);
    const std::string current = runtimes("{ present: true, here: true, mlx: '0.29.1', mlx_lm: '0.28.0',"
                                         " newest_mlx: '0.29.1', newest_mlx_lm: '0.28.0' }");
    CHECK(current.find("data-act=\"mlx-update\"") == std::string::npos);
    // Not installed on a Mac: offered. Nowhere else: not shown.
    CHECK(runtimes("{ present: false, here: true }").find("data-flavor=\"mlx\"") != std::string::npos);
    CHECK(runtimes("{ present: false, here: false }").find(">MLX<") == std::string::npos);
    // The box and the button are above everything, for llama.cpp and MLX both.
    const std::size_t box = current.find("data-path=\"ui.runtime_updates\"");
    CHECK(box != std::string::npos && box < current.find(">MLX<"));
}
