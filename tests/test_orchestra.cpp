// SPDX-License-Identifier: MIT
//
// Crucible's own Python and the orchestrator that runs on it: the digest a
// download is checked against, the pipe, and the process at the other end.
//
// The process tests need a Python. CI has one on PATH, and so does any machine
// building this; the orchestrator itself needs nothing but the standard
// library, so any 3.10 or newer will do.
#include "test_helpers.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>

#if defined(__linux__)
#include <signal.h>
#include <sys/types.h>
#endif

#include "crucible/config/paths.hpp"
#include "crucible/lab/python.hpp"
#include "crucible/orchestra/link.hpp"
#include "crucible/util/http.hpp"
#include "crucible/util/sha256.hpp"
#include "crucible/util/subprocess.hpp"

namespace {

using json = nlohmann::json;

/// A Python on PATH for the tests to run the orchestrator on, or empty.
std::string test_python() {
    if (const char* chosen = std::getenv("CRUCIBLE_PYTHON"); chosen != nullptr && *chosen != '\0') {
        return chosen;
    }
    for (const char* name : {"python3", "python"}) {
        if (util::on_path(name)) {
            return name;
        }
    }
    return {};
}

std::string sha(std::string_view text) {
    util::Sha256 hash;
    hash.update(text);
    return hash.hex();
}

/// A roster of two, as the engine sends it.
json roster_request(const std::string& prompt, const std::string& pinned = {}) {
    return json{
        {"prompt", prompt},
        {"pinned", pinned},
        {"roster", json::array({
            {{"id", "physics"}, {"name", "Physics"}, {"tag", "PHYS"}, {"blurb", "mechanics"},
             {"keywords", {"orbit", "torque"}}, {"examples", json::array()}},
            {{"id", "chemistry"}, {"name", "Chemistry"}, {"tag", "CHEM"}, {"blurb", "reactions"},
             {"keywords", {"reaction"}}, {"examples", json::array()}},
        })},
        {"seats", {{"physics", {{"model", true}}}, {"chemistry", {{"model", true}}}}},
        {"routing", {{"min_confidence", 0.0}, {"default_expert", ""}}},
    };
}

}  // namespace

TEST(sha256_matches_the_published_test_vectors) {
    // FIPS 180-4's own examples, and the empty string.
    CHECK_EQ(sha(""), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    CHECK_EQ(sha("abc"), "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK_EQ(sha("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
             "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    // A million a's, fed in pieces that do not line up with the blocks.
    util::Sha256 hash;
    const std::string piece(997, 'a');
    std::size_t fed = 0;
    while (fed + piece.size() <= 1000000) {
        hash.update(piece);
        fed += piece.size();
    }
    hash.update(std::string(1000000 - fed, 'a'));
    CHECK_EQ(hash.hex(), "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0");
}

TEST(a_file_is_hashed_as_its_bytes) {
    TempDir dir;
    const auto file = dir.path() / "blob";
    { std::ofstream(file, std::ios::binary) << "abc"; }
    CHECK_EQ(util::sha256_file(file), sha("abc"));
    CHECK(util::sha256_file(dir.path() / "missing").empty());
}

TEST(a_digest_is_given_up_on_when_told_to) {
    // What a Stop does to a model being fingerprinted for the benchmarks: the
    // hashing ends between one chunk and the next, and what was read so far
    // is nobody's digest.
    TempDir dir;
    const auto file = dir.path() / "blob";
    { std::ofstream(file, std::ios::binary) << std::string(1 << 20, 'x'); }
    int asked = 0;
    CHECK(util::sha256_file(file, [&asked] { return ++asked == 3; }).empty());
    CHECK_EQ(asked, 3);
    CHECK_EQ(util::sha256_file(file, [] { return false; }), sha(std::string(1 << 20, 'x')));
}

TEST(every_platform_crucible_ships_on_has_a_pinned_python) {
#if (defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))) || defined(__APPLE__) \
    || (defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__)))
    const std::optional<lab::python::Build> build = lab::python::build_here();
    CHECK(build.has_value());
    if (build) {
        CHECK_EQ(build->version, "3.14.9");
        CHECK_EQ(build->sha256.size(), 64u);
        CHECK(build->url.rfind("https://github.com/astral-sh/python-build-standalone/", 0) == 0);
        CHECK(build->bytes > 10'000'000u);
    }
#endif
}

TEST(a_venv_made_from_another_python_is_found_out) {
    // CI names an interpreter of its own, which the check rightly leaves
    // alone; this is about Crucible's own, so the name is put aside meanwhile.
    struct PutAside {
        std::string value;
        bool        had = false;
        PutAside() {
            if (const char* now = std::getenv("CRUCIBLE_PYTHON"); now != nullptr) {
                value = now;
                had   = true;
            }
            unset_env("CRUCIBLE_PYTHON");
        }
        ~PutAside() {
            if (had) {
                set_env("CRUCIBLE_PYTHON", value);
            } else {
                unset_env("CRUCIBLE_PYTHON");
            }
        }
    } aside;

    TempDir dir;
    const ScopedDataHome data(dir.path());
    const std::optional<lab::python::Build> build = lab::python::build_here();
    if (!build) {
        return;
    }
    const auto venv = [&](const std::string& name, const std::filesystem::path& home,
                          const std::string& version_line) {
        const std::filesystem::path place = dir.path() / name;
        std::filesystem::create_directories(place);
        std::ofstream(place / "pyvenv.cfg") << "home = " << home.string()
                                            << "\ninclude-system-site-packages = false\n"
                                            << version_line << "\n";
        return place;
    };
    const std::filesystem::path ours = lab::python::root() / "bin";
    CHECK(lab::python::made_from_another_python(venv("old", ours, "version = 3.12.15")));
    CHECK(lab::python::made_from_another_python(venv("virtualenv", ours, "version_info = 3.12.15.final.0")));
    CHECK(!lab::python::made_from_another_python(venv("same", ours, "version = " + build->version)));
    // Somebody else's Python is not Crucible's to judge, and no venv is not a stale one.
    CHECK(!lab::python::made_from_another_python(venv("system", dir.path() / "elsewhere", "version = 3.12.15")));
    CHECK(!lab::python::made_from_another_python(dir.path() / "nothing"));
    set_env("CRUCIBLE_PYTHON", "python3");
    CHECK(!lab::python::made_from_another_python(venv("named", ours, "version = 3.12.15")));
}

TEST(a_python_download_stopped_halfway_is_carried_on_and_never_half_installed) {
    std::string why;
    if (!util::http::available(why) || !util::on_path("tar")) {
        std::printf("      (no curl or tar; skipped)\n");
        return;
    }
#if defined(_WIN32)
    // tar is handed the archive by its full path, which the GNU tar a Windows
    // runner can have first on PATH reads as a host and a file. The steps
    // around it are the same on every platform.
    std::printf("      (skipped on Windows)\n");
    return;
#else
    namespace fs = std::filesystem;
    TempDir dir;
    const ScopedDataHome data(dir.path() / "data");

    // python-build-standalone's shape: one folder, python/, with the
    // interpreter where Crucible looks for it.
    const fs::path made = dir.path() / "made";
    fs::create_directories(made / "python" / "bin");
    std::ofstream(made / "python" / "bin" / "python3") << "#!/bin/sh\n";
    std::ofstream(made / "python" / "lib.txt") << std::string(200000, 'x');
    const util::Ran packed = util::run({"tar", "-czf", "python.tar.gz", "python"}, made, {}, 60);
    CHECK(packed.started && packed.status == 0);
    const fs::path archive = made / "python.tar.gz";
    std::ifstream in(archive, std::ios::binary);
    const std::string whole((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    CHECK(!whole.empty());
    const lab::python::Build build{"9.9.9", "file://" + archive.generic_string(), whole.size(),
                                   util::sha256_file(archive)};
    const fs::path got = lab::python::detail::download_file(build);

    // A Python already there, which a stop must leave exactly as it was; the
    // leftovers of a run that ended badly; and a part file of another build.
    fs::create_directories(lab::python::root() / "bin");
    std::ofstream(lab::python::root() / "bin" / "python3") << "old";
    fs::create_directories(paths::data_dir() / "python-staging" / "python");
    std::ofstream(paths::data_dir() / "python-download.tar.gz") << "an older Crucible's";
    fs::create_directories(got.parent_path());
    std::ofstream(got.parent_path() / "0123456789abcdef.tar.gz.part") << "another build";

    const auto read = [](const fs::path& file) {
        std::ifstream from(file, std::ios::binary);
        return std::string((std::istreambuf_iterator<char>(from)), std::istreambuf_iterator<char>());
    };
    const auto none = [](const lab::python::Progress&) {};

    // Stopped: wherever it lands, nothing is put in place.
    std::string error;
    CHECK(!lab::python::detail::install(build, none, error, [] { return true; }));
    CHECK_EQ(error, std::string("stopped"));
    CHECK_EQ(read(lab::python::root() / "bin" / "python3"), std::string("old"));
    CHECK(!fs::exists(lab::python::root() / "lib.txt"));
    CHECK(!fs::exists(lab::python::marker_file()));
    CHECK(!fs::exists(got.parent_path() / "0123456789abcdef.tar.gz.part"));
    CHECK(!fs::exists(paths::data_dir() / "python-download.tar.gz"));

    // The next start finishes it, from whatever the stop kept.
    error.clear();
    CHECK(lab::python::detail::install(build, none, error, {}));
    CHECK_EQ(error, std::string());
    CHECK_EQ(read(lab::python::root() / "bin" / "python3"), std::string("#!/bin/sh\n"));
    CHECK_EQ(read(lab::python::root() / "lib.txt").size(), std::size_t{200000});
    CHECK_EQ(lab::python::installed_version(), std::string("9.9.9"));
    CHECK(!fs::exists(got.parent_path()));                       // nothing left over
    CHECK(!fs::exists(paths::data_dir() / "python-staging"));

    // Half of it already fetched, as a stop leaves it: carried on from.
    fs::remove_all(lab::python::root());
    fs::create_directories(got.parent_path());
    std::ofstream(got.string() + ".part", std::ios::binary) << whole.substr(0, whole.size() / 2);
    error.clear();
    CHECK(lab::python::detail::install(build, none, error, {}));
    CHECK_EQ(read(lab::python::root() / "lib.txt").size(), std::size_t{200000});
    CHECK(!fs::exists(got.string() + ".part"));

    // Carried on from, not started again -- which is why what comes of it is
    // checked whole. A part that was never this file is caught and removed,
    // nothing is put in place, and the next start fetches it afresh.
    fs::remove_all(lab::python::root());
    fs::create_directories(got.parent_path());
    std::ofstream(got.string() + ".part", std::ios::binary) << std::string(whole.size() / 2, 'z');
    error.clear();
    CHECK(!lab::python::detail::install(build, none, error, {}));
    CHECK(error.find("not the file it should be") != std::string::npos);
    CHECK(!fs::exists(lab::python::root()));
    CHECK(!fs::exists(got) && !fs::exists(got.string() + ".part"));
    error.clear();
    CHECK(lab::python::detail::install(build, none, error, {}));
    CHECK_EQ(read(lab::python::root() / "lib.txt").size(), std::size_t{200000});
#endif
}

TEST(a_child_can_be_written_to_and_its_errors_kept_apart) {
    const std::string python = test_python();
    if (python.empty()) {
        std::printf("      (no Python on PATH; skipped)\n");
        return;
    }
    TempDir dir;
    util::Subprocess child;
    util::Subprocess::Streams streams;
    streams.input  = true;
    streams.errors = dir.path() / "errors.log";
    std::string error;
    CHECK(child.start({python, "-c",
                       "import sys\n"
                       "line = sys.stdin.readline().strip()\n"
                       "print('noise', file=sys.stderr)\n"
                       "print(line[::-1])\n"},
                      {}, {}, error, streams));
    CHECK(child.write_line("olleh"));
    child.close_input();
    std::string line;
    CHECK(child.read_line(line));
    CHECK_EQ(line, "hello");
    CHECK(!child.read_line(line));   // nothing else: the noise went to the file
    CHECK_EQ(child.wait(), 0);
    std::ifstream in(streams.errors);
    std::string said;
    std::getline(in, said);
    CHECK_EQ(said, "noise");
}

TEST(the_orchestrator_answers_over_the_pipe) {
    const std::string python = test_python();
    if (python.empty()) {
        std::printf("      (no Python on PATH; skipped)\n");
        return;
    }
    TempDir dir;
    ScopedDataHome home(dir.path());
    const char* had = std::getenv("CRUCIBLE_PYTHON");
    const std::string previous = had != nullptr ? had : "";
    set_env("CRUCIBLE_PYTHON", python);

    orchestra::Link link;
    const json pong = link.call("ping", {{"say", "hi"}});
    CHECK_EQ(pong.value("pong", ""), "hi");

    // A pinned route asks the core nothing.
    const json pinned = link.call("route", roster_request("anything", "chemistry"));
    CHECK_EQ(pinned.value("expert", ""), "chemistry");
    CHECK_EQ(pinned.value("source", ""), "pinned");

    // With no delegator it routes on keywords, having asked whether there is one.
    std::vector<std::string> asked;
    std::mutex               asked_mutex;
    link.set_handler([&](const std::string& method, const json&) {
        const std::lock_guard<std::mutex> lock(asked_mutex);
        asked.push_back(method);
        return json{{"available", false}};
    });
    const json routed = link.call("route", roster_request("what holds a satellite in orbit"));
    CHECK_EQ(routed.value("expert", ""), "physics");
    CHECK_EQ(routed.value("source", ""), "keywords");
    // Opened and closed: between the two the core keeps the delegator.
    CHECK((asked == std::vector<std::string>{"delegator.ready", "delegator.done"}));

    // A core that cannot answer makes the call fail, with the reason.
    link.set_handler([](const std::string&, const json&) -> json {
        throw std::runtime_error("no delegator here");
    });
    bool threw = false;
    try {
        link.call("route", roster_request("a question"));
    } catch (const std::runtime_error& e) {
        threw = std::string(e.what()).find("no delegator here") != std::string::npos;
    }
    CHECK(threw);

    // Several calls at once, from several threads: each gets its own answer.
    std::vector<std::thread> callers;
    std::vector<std::string> said(4);
    for (std::size_t i = 0; i < said.size(); ++i) {
        callers.emplace_back([&link, &said, i] {
            said[i] = link.call("ping", {{"say", "caller " + std::to_string(i)}}).value("pong", "");
        });
    }
    for (std::thread& caller : callers) {
        caller.join();
    }
    for (std::size_t i = 0; i < said.size(); ++i) {
        CHECK_EQ(said[i], "caller " + std::to_string(i));
    }

    // Gone, and back on the next call.
    link.stop();
    CHECK(!link.running());
    CHECK_EQ(link.call("ping", {{"say", "again"}}).value("pong", ""), "again");
    link.stop();
    if (previous.empty()) {
        unset_env("CRUCIBLE_PYTHON");
    } else {
        set_env("CRUCIBLE_PYTHON", previous);
    }
}

#if defined(__linux__)
namespace {

/// The orchestrator this process started, by its pid, or 0: the child whose
/// command line runs crucible_orchestrator, as /proc lists this process's
/// children.
pid_t orchestrator_pid() {
    std::error_code ec;
    for (const auto& task : std::filesystem::directory_iterator("/proc/self/task", ec)) {
        std::ifstream children(task.path() / "children");
        pid_t pid = 0;
        while (children >> pid) {
            std::ifstream in("/proc/" + std::to_string(pid) + "/cmdline", std::ios::binary);
            const std::string command{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
            if (command.find("crucible_orchestrator") != std::string::npos) {
                return pid;
            }
        }
    }
    return 0;
}

}  // namespace

TEST(an_orchestrator_that_dies_fails_the_calls_waiting_on_it_and_its_answers_go_nowhere) {
    const std::string python = test_python();
    if (python.empty()) {
        std::printf("      (no Python on PATH; skipped)\n");
        return;
    }
    TempDir dir;
    ScopedDataHome home(dir.path());
    const char* had = std::getenv("CRUCIBLE_PYTHON");
    const std::string previous = had != nullptr ? had : "";
    set_env("CRUCIBLE_PYTHON", python);

    // The core keeps the orchestrator's first question waiting until told.
    // It says which process asked, as a handler's Stop reads it.
    orchestra::Link            link;
    std::atomic<bool>          asked{false};
    std::atomic<bool>          release{false};
    std::atomic<std::uint64_t> first_asker{0};
    std::atomic<std::uint64_t> last_asker{0};
    link.set_handler([&](const std::string& method, const json&) {
        last_asker = orchestra::Link::asker();
        if (method == "delegator.ready" && !asked.exchange(true)) {
            first_asker = orchestra::Link::asker();
            while (!release.load()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
        return json{{"available", false}};
    });
    std::atomic<bool> threw{false};
    std::thread caller([&] {
        try {
            link.call("route", roster_request("what holds a satellite in orbit"));
        } catch (const std::runtime_error&) {
            threw = true;
        }
    });
    for (int waited = 0; waited < 3000 && !asked.load(); ++waited) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(asked.load());

    // Killed while it waits on the core: the call waiting on it fails.
    const pid_t pid = orchestrator_pid();
    CHECK(pid > 0);
    if (pid > 0) {
        ::kill(pid, SIGKILL);
    }
    caller.join();
    CHECK(threw.load());
    // And the request still being answered for it is known to be nobody's:
    // what a reply's Stop asks, so the reply ends rather than runs on.
    CHECK(first_asker.load() != 0);
    CHECK(link.ended(first_asker.load()));
    CHECK_EQ(orchestra::Link::asker(), std::uint64_t{0});   // this thread answers nothing

    // The next call starts another. The answer the first was still giving
    // goes nowhere: that one would take it for an answer to a request of
    // its own, which it numbers from 1 again.
    CHECK_EQ(link.call("ping", {{"say", "again"}}).value("pong", ""), "again");
    link.call("route", roster_request("what holds a satellite in orbit"));
    CHECK(last_asker.load() != first_asker.load());
    CHECK(!link.ended(last_asker.load()));
    release = true;
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_EQ(link.call("ping", {{"say", "still"}}).value("pong", ""), "still");
    link.stop();
    std::ifstream in(orchestra::Link::log_file());
    const std::string log{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    CHECK(log.find("nobody was waiting for") == std::string::npos);

    if (previous.empty()) {
        unset_env("CRUCIBLE_PYTHON");
    } else {
        set_env("CRUCIBLE_PYTHON", previous);
    }
}

TEST(a_python_that_does_not_start_is_said_in_its_own_words) {
    // One with a part of it missing ends before the orchestrator has said a
    // word, and what was shown for that was an error of the JSON library's.
    TempDir dir;
    ScopedDataHome home(dir.path());
    const std::filesystem::path broken = dir.path() / "python3";
    {
        std::ofstream out(broken);
        out << "#!/bin/sh\necho \"No module named 'encodings'\" >&2\nexit 1\n";
    }
    std::filesystem::permissions(broken, std::filesystem::perms::owner_all);
    const char* had = std::getenv("CRUCIBLE_PYTHON");
    const std::string previous = had != nullptr ? had : "";
    set_env("CRUCIBLE_PYTHON", broken.string());

    orchestra::Link link;
    for (int time = 0; time < 2; ++time) {   // and the same the next time it is asked
        std::string said;
        try {
            link.call("ping", {{"say", "hi"}});
        } catch (const std::exception& e) {
            said = e.what();
        }
        CHECK_EQ(said, std::string("the orchestrator stopped during start\nNo module named 'encodings'"));
    }

    if (previous.empty()) {
        unset_env("CRUCIBLE_PYTHON");
    } else {
        set_env("CRUCIBLE_PYTHON", previous);
    }
}
#endif

TEST(an_old_conversation_is_named_only_by_a_delegator_already_loaded) {
    const std::string python = test_python();
    if (python.empty()) {
        std::printf("      (no Python on PATH; skipped)\n");
        return;
    }
    TempDir dir;
    ScopedDataHome home(dir.path());
    const char* had = std::getenv("CRUCIBLE_PYTHON");
    const std::string previous = had != nullptr ? had : "";
    set_env("CRUCIBLE_PYTHON", python);

    // A core with no delegator in memory, which says what it was asked.
    orchestra::Link link;
    std::vector<json> ready;
    std::mutex        ready_mutex;
    link.set_handler([&](const std::string& method, const json& params) {
        const std::lock_guard<std::mutex> lock(ready_mutex);
        if (method == "delegator.ready") {
            ready.push_back(params);
        }
        return json{{"available", false}};
    });
    const json excerpt = "Question: how fast is the ISS\nAnswer: 7.7 km/s";

    // The conversation on screen is named by its opening words.
    CHECK_EQ(link.call("name.session", {{"excerpt", excerpt}}).value("name", ""),
             std::string("How fast is the ISS"));
    // One from before names, in passing, is not -- and the core is told not
    // to load a delegator for it.
    CHECK_EQ(link.call("name.session", {{"excerpt", excerpt}, {"spare", true}}).value("name", "?"),
             std::string());
    CHECK_EQ(ready.size(), std::size_t{2});
    if (ready.size() == 2) {
        CHECK(!ready[0].contains("load"));
        CHECK_EQ(ready[1].value("load", true), false);
    }

    link.stop();
    if (previous.empty()) {
        unset_env("CRUCIBLE_PYTHON");
    } else {
        set_env("CRUCIBLE_PYTHON", previous);
    }
}

TEST(every_file_of_the_orchestrator_is_compiled_in) {
    // The package is listed twice, in CMakeLists.txt and src/orchestra/package.cpp,
    // and a file added to the folder but to neither would be missing from every
    // build without anything failing until it was imported.
    TempDir dir;
    std::string error;
    CHECK(orchestra::write_package(dir.path(), error));
    std::set<std::string> written;
    for (const auto& entry : std::filesystem::directory_iterator(dir.path() / "crucible_orchestrator")) {
        written.insert(entry.path().filename().string());
    }
    const std::filesystem::path source =
        std::filesystem::path(CRUCIBLE_SOURCE_DIR) / "scripts" / "orchestrator" / "crucible_orchestrator";
    for (const auto& entry : std::filesystem::directory_iterator(source)) {
        if (entry.path().extension() == ".py") {
            CHECK(written.count(entry.path().filename().string()) == 1);
            if (written.count(entry.path().filename().string()) == 0) {
                std::printf("      %s is not compiled in\n", entry.path().filename().string().c_str());
            }
        }
    }
    // And nothing the folder no longer has: a module taken out of it, as the
    // build loop's were, goes from both lists too.
    for (const std::string& name : written) {
        CHECK(std::filesystem::exists(source / name));
        if (!std::filesystem::exists(source / name)) {
            std::printf("      %s is compiled in but not in the folder\n", name.c_str());
        }
    }
}
