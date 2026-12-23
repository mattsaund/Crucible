// SPDX-License-Identifier: MIT
//
// A runtime with no model in it, for the core's tests.
//
// Crucible runs a model on another runtime by starting that runtime's program
// on it (runner/server.hpp). A test puts this program where that one would be,
// so that installing one, bringing a model up on it, asking it, updating it
// and deleting it can be tested on any machine and in a second. It is started
// as SmaLLM is:
//
//     <program> serve <model> --host 127.0.0.1 --port <port> [--ctx ...]
//     <program> devices
//
// It is uv as well, letting its cache go of packages ("cache clean ..."): it
// writes a file called "cleaning" beside itself, and is at it until there is
// one called "enough".
//
// What it does is in the model's file, as JSON after a GGUF's four letters,
// or on the line after a GGUF's header:
//
//     "says"     what it answers, "Hello from the stand-in." without it
//     "calls"    what it calls first when it is offered tools, a call each
//                time it is asked: {"name": ..., "arguments": {...}}
//     "untooled" what it says, with HTTP 400, when it is offered any
//     "garbled"  how many of its answers with tools on offer it cannot read
//                itself, and gives up on after a word as llama.cpp's does
//     "holds"    how many bytes of messages and tools its context takes. More
//                are refused the way llama.cpp's server refuses them, or with
//     "full"     which is what it says then
//     "refuses"  what it prints before it ends without having started
//     "unread"   the same, when it is told of a reader for the model's calls
//     "fails"    what it prints once it has answered with HTTP 500, and stays
//     "breaks"   what it prints before it ends in the middle of an answer
//
// A file called "broken" beside the program makes it a version that starts
// nothing. Every start, and every question, is a line of JSON in the file
// started.jsonl beside the model.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <httplib.h>
#include <nlohmann/json.hpp>

using json = nlohmann::json;

namespace {

std::filesystem::path beside;   // the model's folder

void keep(const json& line) {
    static std::mutex                 mutex;
    const std::lock_guard<std::mutex> lock(mutex);
    std::ofstream(beside / "started.jsonl", std::ios::binary | std::ios::app) << line.dump() << '\n';
}

json reads(const std::filesystem::path& model) {
    std::ifstream     in(model, std::ios::binary);
    const std::string text(std::istreambuf_iterator<char>(in), {});
    const std::size_t line = text.rfind("\n{");
    const std::size_t from = line == std::string::npos ? text.find('{') : line + 1;
    json said = from == std::string::npos ? json() : json::parse(text.substr(from), nullptr, /*allow_exceptions=*/false);
    return said.is_object() ? said : json::object();
}

json environment() {
    json out = json::object();
    for (const char* name : {"HOME", "HF_HOME", "HF_TOKEN", "OPENAI_API_KEY", "CUDA_VISIBLE_DEVICES", "PYTHONPATH",
                             "HF_HUB_OFFLINE"}) {
        if (const char* value = std::getenv(name); value != nullptr) {
            out[name] = value;
        }
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    const std::vector<std::string> args(argv + 1, argv + argc);
    std::error_code                ec;
    if (args.empty() || args[0] == "devices") {
        std::cout << "0  This processor  (processor, 1 GB of memory)" << std::endl;
        return 0;
    }
    if (args[0] == "cache") {
        const std::filesystem::path here = std::filesystem::path(argv[0]).parent_path();
        std::ofstream(here / "cleaning") << "\n";
        for (int i = 0; i < 1000 && !std::filesystem::exists(here / "enough", ec); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return 0;
    }
    if (std::filesystem::exists(std::filesystem::path(argv[0]).parent_path() / "broken", ec)) {
        std::cout << "smallm: error: this version starts nothing" << std::endl;
        return 1;
    }
    int port = 0;
    for (std::size_t i = 0; i + 1 < args.size(); ++i) {
        if (args[i] == "--port") {
            port = std::atoi(args[i + 1].c_str());
        }
    }
    const std::filesystem::path model = args.size() > 1 ? args[1] : std::string();
    beside                            = model.parent_path();
    const json does                   = reads(model);
    keep({{"program", argv[0]}, {"args", args}, {"env", environment()},
          {"folder", std::filesystem::current_path(ec).string()}});
    std::cout << "a line that says nothing much" << std::endl;
    const bool told = std::find(args.begin(), args.end(), "--tool-call-parser") != args.end();
    if (does.contains("refuses") || (told && does.contains("unread"))) {
        std::cout << does.value(does.contains("refuses") ? "refuses" : "unread", std::string()) << std::endl;
        return 1;
    }

    httplib::Server server;
    server.Get("/health", [](const httplib::Request&, httplib::Response& res) {
        res.set_content("{\"status\": \"ok\"}", "application/json");
    });
    server.Post("/v1/chat/completions", [&does](const httplib::Request& req, httplib::Response& res) {
        const json asked = json::parse(req.body, nullptr, /*allow_exceptions=*/false);
        keep({{"asked", asked}});
        const std::string says = does.value("says", std::string("Hello from the stand-in."));
        const json        used{{"prompt_tokens", 7}, {"completion_tokens", 5}, {"total_tokens", 12}};
        if (does.contains("fails")) {
            // The answer first and the reason after it, as Python's servers do.
            res.status = 500;
            res.set_content("Internal Server Error", "text/plain");
            std::thread([text = does.value("fails", std::string())] {
                std::this_thread::sleep_for(std::chrono::milliseconds(150));
                std::cout << "INFO: \"POST /v1/chat/completions\" 500 Internal Server Error\n" << text << std::endl;
            }).detach();
            return;
        }
        const bool        offered = asked.contains("tools");
        const std::size_t holds   = does.value("holds", std::size_t{0});
        const std::size_t given   = asked.value("messages", json::array()).dump().size()
                                + (offered ? asked["tools"].dump().size() : 0);
        if (holds > 0 && given > holds) {
            res.status = 400;
            res.set_content(json{{"error",
                                  {{"message", does.value("full", "request (" + std::to_string(given * 8192 / holds)
                                                                      + " tokens) exceeds the available context size "
                                                                        "(8192 tokens), try increasing it")}}}}
                                .dump(),
                            "application/json");
            return;
        }
        if (offered && does.contains("untooled")) {
            res.status = 400;
            res.set_content(json{{"error", {{"message", does["untooled"]}}}}.dump(), "application/json");
            return;
        }
        // What came of the calls it has made is in the conversation.
        std::size_t made = 0;
        for (const json& message : asked.value("messages", json::array())) {
            made += message.value("role", std::string()) == "tool" ? 1 : 0;
        }
        const json calls = does.value("calls", json::array());
        const json call  = offered && made < calls.size() ? calls[made] : json();
        if (!asked.value("stream", false)) {
            res.set_content(json{{"object", "chat.completion"},
                                 {"choices", {{{"index", 0},
                                               {"message", {{"role", "assistant"}, {"content", says}}},
                                               {"finish_reason", "stop"}}}},
                                 {"usage", used}}
                                .dump(),
                            "application/json");
            return;
        }
        const auto piece = [](const json& delta, const json& finish) {
            return "data: "
                 + json{{"object", "chat.completion.chunk"},
                        {"choices", {{{"index", 0}, {"delta", delta}, {"finish_reason", finish}}}}}
                       .dump()
                 + "\n\n";
        };
        static std::atomic<int> gave_up{0};
        if (offered && gave_up < does.value("garbled", 0)) {
            ++gave_up;
            res.set_content(piece({{"role", "assistant"}, {"content", "$$\\text"}}, nullptr) + "data: "
                                + json{{"error",
                                        {{"code", 500},
                                         {"message", "The model produced output that does not match the expected peg-native format"},
                                         {"type", "server_error"}}}}
                                      .dump()
                                + "\n\n",
                            "text/event-stream");
            return;
        }
        if (!call.is_null()) {
            // Its name, and then its arguments in two halves.
            const std::string given = call.value("arguments", json::object()).dump();
            const auto        part  = [&piece](const json& function, const json& more) {
                json one{{"index", 0}, {"function", function}};
                one.update(more);
                return piece({{"tool_calls", {one}}}, nullptr);
            };
            res.set_content(part({{"name", call["name"]}, {"arguments", ""}}, {{"id", "call_" + std::to_string(made)}, {"type", "function"}})
                                + part({{"arguments", given.substr(0, given.size() / 2)}}, json::object())
                                + part({{"arguments", given.substr(given.size() / 2)}}, json::object())
                                + piece(json::object(), "tool_calls") + "data: " + json{{"choices", json::array()}, {"usage", used}}.dump()
                                + "\n\ndata: [DONE]\n\n",
                            "text/event-stream");
            return;
        }
        res.set_chunked_content_provider("text/event-stream", [&does, says, used, piece](std::size_t, httplib::DataSink& sink) {
            const std::string first = piece({{"role", "assistant"}, {"content", says.substr(0, says.size() / 2)}}, nullptr);
            sink.write(first.data(), first.size());
            if (does.contains("breaks")) {
                std::cout << does.value("breaks", std::string()) << std::endl;
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                std::_Exit(3);
            }
            const std::string rest = piece({{"content", says.substr(says.size() / 2)}}, nullptr) + piece(json::object(), "stop")
                                   + "data: " + json{{"choices", json::array()}, {"usage", used}}.dump()
                                   + "\n\ndata: [DONE]\n\n";
            sink.write(rest.data(), rest.size());
            sink.done();
            return true;
        });
    });
    return server.listen("127.0.0.1", port) ? 0 : 1;
}
