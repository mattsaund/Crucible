// SPDX-License-Identifier: MIT
//
// Whether a runtime fetched for this Crucible works on this machine, and
// going back from one that does not. See runtime/trial.hpp.
#include "test_helpers.hpp"

#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>

#if defined(_WIN32)
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#else
#  include <signal.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

#include "crucible/runtime/trial.hpp"
#include "crucible/util/file_lock.hpp"

using namespace crucible;

namespace {

/// A program that does nothing until it is ended, for its number.
class Other {
public:
    Other() {
#if defined(_WIN32)
        STARTUPINFOW starting{};
        starting.cb          = sizeof starting;
        wchar_t command[]    = L"cmd /c \"ping -n 60 127.0.0.1 > NUL\"";
        started_ = CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                                  &starting, &process_) != 0;
#else
        pid_ = fork();
        if (pid_ == 0) {
            pause();
            _exit(0);
        }
#endif
    }
    ~Other() { end(); }
    Other(const Other&)            = delete;
    Other& operator=(const Other&) = delete;

    unsigned long pid() const {
#if defined(_WIN32)
        return process_.dwProcessId;
#else
        return static_cast<unsigned long>(pid_);
#endif
    }

    void end() {
        if (ended_) {
            return;
        }
        ended_ = true;
#if defined(_WIN32)
        if (started_) {
            TerminateProcess(process_.hProcess, 0);
            WaitForSingleObject(process_.hProcess, INFINITE);
            CloseHandle(process_.hThread);
            CloseHandle(process_.hProcess);
        }
#else
        kill(pid_, SIGKILL);
        waitpid(pid_, nullptr, 0);
#endif
    }

private:
    bool ended_ = false;
#if defined(_WIN32)
    bool                started_ = false;
    PROCESS_INFORMATION process_{};
#else
    pid_t pid_ = -1;
#endif
};

/// The number of a process that has ended.
unsigned long ended_process() {
    Other other;
    other.end();
    return other.pid();
}

std::size_t files_in(const std::filesystem::path& folder) {
    std::size_t     many = 0;
    std::error_code ec;
    for ([[maybe_unused]] const auto& entry : std::filesystem::directory_iterator(folder, ec)) {
        ++many;
    }
    return many;
}

}  // namespace

TEST(a_runtime_that_ended_the_program_in_the_middle_is_not_run_on_again) {
    TempDir                     dir;
    const std::filesystem::path core = dir.path() / "1.8.0" / "b13700";
    std::filesystem::create_directories(core);
    std::string what;

    // Nothing tried yet, and one that got through what it tried.
    CHECK(trial::may_run(core, what));
    const unsigned long gone = ended_process();
    CHECK(gone != 0);
    trial::begin(core, "starting", gone);
    trial::end(core, gone);
    CHECK(trial::may_run(core, what));
    CHECK_EQ(files_in(core), std::size_t{0});

    // One that did not, and what it was at.
    trial::begin(core, "loading model.gguf", gone);
    CHECK(!trial::may_run(core, what));
    CHECK_EQ(what, std::string("loading model.gguf"));
    // Told once: what is left is what the launcher makes of it.
    CHECK_EQ(files_in(core), std::size_t{0});
}

TEST(a_runtime_a_model_has_answered_on_gets_a_second_chance) {
    TempDir                     dir;
    const std::filesystem::path core = dir.path() / "b13700";
    std::filesystem::create_directories(core);
    std::ofstream(core / "works") << '\n';
    const unsigned long gone = ended_process();
    std::string         what;

    trial::begin(core, "loading model.gguf", gone);
    CHECK(trial::may_run(core, what));
    // Twice running, and it is gone back from.
    trial::begin(core, "loading model.gguf", gone);
    CHECK(!trial::may_run(core, what));

    // Chosen again by hand, it starts afresh.
    trial::begin(core, "loading model.gguf", gone);
    CHECK(trial::may_run(core, what));
}

TEST(another_crucible_in_the_middle_of_a_load_has_not_crashed) {
    TempDir                     dir;
    const std::filesystem::path core = dir.path() / "b13700";
    std::filesystem::create_directories(core);
    // The window loads a model while cruciblecli starts.
    Other window;
    trial::begin(core, "loading model.gguf", window.pid());
    std::string what;
    CHECK(trial::may_run(core, what));
    CHECK_EQ(files_in(core), std::size_t{1});
    window.end();
    CHECK(!trial::may_run(core, what));
}

TEST(the_runtimes_given_up_on_are_kept_a_line_each) {
    TempDir dir;
    CHECK(trial::given_up(dir.path(), "b13700").empty());
    trial::give_up(dir.path(), "b13700", "loading model.gguf");
    trial::give_up(dir.path(), "b1370", "starting: a library\nis missing");
    CHECK_EQ(trial::given_up(dir.path(), "b13700"), std::string("loading model.gguf"));
    CHECK_EQ(trial::given_up(dir.path(), "b1370"), std::string("starting: a library is missing"));
    // Again, for something else: the last is what is said.
    trial::give_up(dir.path(), "b13700", "answering");
    CHECK_EQ(trial::given_up(dir.path(), "b13700"), std::string("answering"));
    trial::forgive(dir.path(), "b13700");
    CHECK(trial::given_up(dir.path(), "b13700").empty());
    CHECK(!trial::given_up(dir.path(), "b1370").empty());
    trial::forgive(dir.path(), "b1370");
    CHECK_EQ(files_in(dir.path()), std::size_t{0});
}

TEST(a_job_one_crucible_has_in_hand_is_not_started_by_another) {
    TempDir dir;
    const std::filesystem::path file = dir.path() / "runtimes" / "fetching.lock";
    {
        const util::FileLock mine(file);
        CHECK(static_cast<bool>(mine));
        const util::FileLock other(file);
        CHECK(!static_cast<bool>(other));
    }
    const util::FileLock after(file);
    CHECK(static_cast<bool>(after));
}
