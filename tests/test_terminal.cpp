// SPDX-License-Identifier: MIT
//
// The shelf's terminal (tools/terminal.hpp), and keeping what the shelf
// holds: a build as one archive, a thing on it shown in the viewer.
#include "test_helpers.hpp"

#include <chrono>
#include <thread>

#include <miniz.h>

#if !defined(_WIN32)
#  include <sys/resource.h>
#endif

#include "crucible/api/surface.hpp"
#include "crucible/session/shelf.hpp"
#include "crucible/tools/terminal.hpp"
#include "crucible/util/format.hpp"
#include "crucible/util/text.hpp"
#include "crucible/util/zip.hpp"

namespace {

using namespace crucible;
namespace terminal = tools::terminal;

/// What terminal `id` prints until `wanted` is in it, or ten seconds pass.
std::string read_until(int id, const std::string& wanted) {
    std::string   seen;
    std::uint64_t since = 0;
    const auto    until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < until && seen.find(wanted) == std::string::npos) {
        const std::optional<terminal::Output> out = terminal::read(id, since);
        if (!out) {
            break;
        }
        seen += out->data;
        since = out->next;
        if (!out->running && out->data.empty()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return seen;
}

/// A shell plain enough to be the same everywhere it runs.
terminal::Options plain_shell(const std::filesystem::path& where) {
    terminal::Options options;
    options.cwd  = where;
    options.cols = 100;
    options.rows = 30;
#if defined(_WIN32)
    options.command = {"cmd.exe"};
#else
    options.command = {"/bin/sh"};
#endif
    return options;
}

}  // namespace

TEST(a_terminal_runs_a_shell_in_the_project_and_says_what_it_prints) {
    const TempDir temp;
    std::string   error;
    const int     id = terminal::open(plain_shell(temp.path()), error);
    CHECK(id > 0);
    CHECK_EQ(error, std::string());
    if (id == 0) {
        return;
    }
    // What is typed is run, where the project is, and what it printed read.
#if defined(_WIN32)
    CHECK(terminal::write(id, "echo made-in-%CD%\r"));
    CHECK(read_until(id, temp.path().filename().string()).find(temp.path().filename().string()) != std::string::npos);
#else
    CHECK(terminal::write(id, "echo made-in-$((40+2))\r"));
    CHECK(read_until(id, "made-in-42").find("made-in-42") != std::string::npos);
    CHECK(terminal::write(id, "pwd\r"));
    CHECK(read_until(id, temp.path().filename().string()).find(temp.path().filename().string()) != std::string::npos);
    // It is a terminal, and the size it was given, then the size it is told.
    CHECK(terminal::write(id, "stty size\r"));
    CHECK(read_until(id, "30 100").find("30 100") != std::string::npos);
    CHECK(terminal::resize(id, 120, 40));
    CHECK(terminal::write(id, "stty size\r"));
    CHECK(read_until(id, "40 120").find("40 120") != std::string::npos);
#endif
    // Listed while it is open, and gone once closed.
    bool listed = false;
    for (const terminal::Info& one : terminal::list()) {
        listed = listed || one.id == id;
    }
    CHECK(listed);
    CHECK(terminal::close(id));
    CHECK(!terminal::read(id, 0).has_value());
    CHECK(!terminal::write(id, "x"));
    CHECK(!terminal::close(id));
}

TEST(a_terminal_whose_shell_ends_says_how_and_takes_no_more) {
    const TempDir temp;
    std::string   error;
    const int     id = terminal::open(plain_shell(temp.path()), error);
    CHECK(id > 0);
    if (id == 0) {
        return;
    }
    CHECK(terminal::write(id, "exit 3\r"));
    bool ended = false;
    int  status = -1;
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!ended && std::chrono::steady_clock::now() < until) {
        const std::optional<terminal::Output> out = terminal::read(id, 0);
        ended  = out && !out->running;
        status = out ? out->status : -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    CHECK(ended);
    CHECK_EQ(status, 3);
    CHECK(!terminal::write(id, "echo hello\r"));
    CHECK(terminal::close(id));
}

TEST(a_terminal_says_how_much_it_has_printed_and_is_read_up_to_a_point) {
    // A page loaded again plays what a terminal printed up to where the page
    // before it had read, and no further: what was asked there was answered
    // there, and what comes after is asked of the new one.
    const TempDir temp;
    std::string   error;
    const int     id = terminal::open(plain_shell(temp.path()), error);
    CHECK(id > 0);
    if (id == 0) {
        return;
    }
#if defined(_WIN32)
    CHECK(terminal::write(id, "echo made\r"));
    CHECK(read_until(id, "made").find("made") != std::string::npos);
#else
    CHECK(terminal::write(id, "printf 'x\\303\\251y\\n'\r"));
    CHECK(read_until(id, "x\xc3\xa9y").find("x\xc3\xa9y") != std::string::npos);
#endif
    std::uint64_t printed = 0;
    for (const terminal::Info& one : terminal::list()) {
        if (one.id == id) {
            printed = one.printed;
        }
    }
    const std::optional<terminal::Output> all = terminal::read(id, 0, std::size_t{4} << 20);
    CHECK(all.has_value());
    if (!all) {
        return;
    }
    CHECK(printed > 0 && printed <= all->next);
#if !defined(_WIN32)
    // Up to a point and no further, and short of it when the point is inside
    // a character. Nothing is lost yet, so a place in the text is a count of
    // bytes.
    const std::size_t at = all->data.find("x\xc3\xa9y");
    CHECK(at != std::string::npos);
    const std::optional<terminal::Output> short_of = terminal::read(id, 0, terminal::kMostRead, at + 2);
    CHECK(short_of && short_of->data == all->data.substr(0, at + 1) && short_of->next == at + 1);
    const std::optional<terminal::Output> on = terminal::read(id, at + 1, terminal::kMostRead, at + 3);
    CHECK(on && on->data == "\xc3\xa9" && on->next == at + 3);
    const std::optional<terminal::Output> none = terminal::read(id, at + 3, terminal::kMostRead, at + 3);
    CHECK(none && none->data.empty() && none->next == at + 3);
#endif
    // The page asks the same of the surface.
    struct Host : api::Host {
        std::filesystem::path root;
        std::filesystem::path project_root() const override { return root; }
    } host;
    host.root = temp.path();
    api::Surface surface(host);
    const auto ask = [&surface](const nlohmann::json& request) {
        return nlohmann::json::parse(surface.handle(request.dump()));
    };
    bool                 listed  = false;
    const nlohmann::json listing = ask({{"id", 1}, {"method", "term.list"}});
    for (const nlohmann::json& one : listing["result"]["terminals"]) {
        if (one.value("id", 0) == id) {
            listed = true;
            CHECK(one.value("printed", std::uint64_t{0}) >= printed);
        }
    }
    CHECK(listed);
    const nlohmann::json first =
        ask({{"id", 1}, {"method", "term.read"}, {"params", {{"id", id}, {"since", 0}, {"until", 2}}}});
    CHECK_EQ(first["result"].value("next", std::uint64_t{0}), std::uint64_t{2});
    CHECK_EQ(first["result"].value("data", std::string()), all->data.substr(0, 2));
    CHECK(terminal::close(id));
}

TEST(a_terminal_opening_takes_turns_with_a_program_being_started) {
#if !defined(_WIN32)
    // A program started on another thread as a terminal opens inherits none
    // of what the terminal holds: one holding its master open would keep it
    // from ever hanging up. The two take turns, as programs being started do,
    // since a Mac can make a descriptor close-on-exec only once it is made.
    const TempDir                temp;
    std::atomic<int>             opened{-1};
    std::unique_lock<std::mutex> held(util::spawn_lock());
    std::thread opener([&temp, &opened] {
        std::string error;
        opened.store(terminal::open(plain_shell(temp.path()), error));
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    CHECK_EQ(opened.load(), -1);
    held.unlock();
    opener.join();
    CHECK(opened.load() > 0);
#  if defined(__linux__)
    // And a program started while it is open has nothing of it.
    const util::Ran ran = util::run({"/bin/sh", "-c", "for f in /proc/$$/fd/*; do readlink \"$f\"; done"}, {}, {}, 10);
    CHECK(ran.output.find("pipe:") != std::string::npos);   // its own output, so the list was read
    CHECK(ran.output.find("ptmx") == std::string::npos);
#  endif
    if (opened.load() > 0) {
        CHECK(terminal::close(opened.load()));
    }
#endif
}

TEST(what_a_terminal_printed_is_read_on_from_where_the_reader_is_and_never_through_a_character) {
    const TempDir temp;
    std::string   error;
    const int     id = terminal::open(plain_shell(temp.path()), error);
    CHECK(id > 0);
    if (id == 0) {
        return;
    }
#if !defined(_WIN32)
    // Two reads in very small pieces put back together are what was printed,
    // whole characters each time.
    CHECK(terminal::write(id, "printf 'caf\\303\\251 \\342\\202\\254\\n'\r"));
    CHECK(read_until(id, "caf\xc3\xa9 \xe2\x82\xac").find("caf\xc3\xa9 \xe2\x82\xac") != std::string::npos);
    std::string   again;
    std::uint64_t since = 0;
    for (int step = 0; step < 10000; ++step) {
        const std::optional<terminal::Output> out = terminal::read(id, since, 5);
        if (!out || out->data.empty()) {
            break;
        }
        CHECK(crucible::detail::is_utf8(out->data));
        again += out->data;
        since = out->next;
    }
    CHECK(again.find("caf\xc3\xa9 \xe2\x82\xac") != std::string::npos);
#endif
    terminal::close_all();
    CHECK(!terminal::read(id, 0).has_value());
}

TEST(a_terminal_opened_once_every_one_has_been_ended_is_ended_too) {
    // The window closes and every terminal is ended, and one a worker was
    // still opening then is ended as soon as it has started, rather than kept
    // where nothing would end it. None opens in this process after that, so
    // this case and the one before it are the last to open one.
    terminal::close_all();
    const TempDir     temp;
    terminal::Options options = plain_shell(temp.path());
#if !defined(_WIN32)
    options.command = {"/bin/sh", "-c", "while :; do echo beat >> beats; sleep 0.05; done"};
#endif
    std::string error;
    CHECK_EQ(terminal::open(options, error), 0);
    CHECK_EQ(error, std::string("Crucible is closing"));
    CHECK(terminal::list().empty());
#if !defined(_WIN32)
    // Gone, and nothing it ran goes on.
    const auto beats = [&temp] {
        std::error_code ec;
        const std::uintmax_t size = std::filesystem::file_size(temp.path() / "beats", ec);
        return ec ? std::uintmax_t{0} : size;
    };
    const std::uintmax_t before = beats();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK_EQ(beats(), before);
#endif
}

TEST(a_build_saved_as_one_archive_is_one_every_archive_program_reads) {
    const TempDir temp;
    const std::filesystem::path build = temp.path() / "site";
    std::filesystem::create_directories(build / "css");
    std::filesystem::create_directories(build / "node_modules" / "left-pad");
    std::filesystem::create_directories(build / ".git");
    {
        // Binary, so a Windows run writes the same bytes as any other.
        const auto binary = std::ios::binary;
        std::ofstream(build / "index.html", binary) << "<h1>Hi</h1>\n" << std::string(5000, 'x');
        std::ofstream(build / "css" / "style.css", binary) << "body { color: red; }\n";
        std::ofstream(build / "node_modules" / "left-pad" / "index.js", binary) << "module.exports = 1;\n";
        std::ofstream(build / ".git" / "HEAD", binary) << "ref: refs/heads/main\n";
        std::ofstream(build / "empty.txt", binary);
    }
    const std::filesystem::path target = temp.path() / "out" / "site.zip";
    CHECK_EQ(shelf::save_archive(build, target), std::string());
    CHECK(std::filesystem::exists(target));
    CHECK(!std::filesystem::exists(temp.path() / "out" / "site.zip.part"));

    // miniz's reader, which is strict about the headers, finds each file
    // whole and nothing of what an archive of a build leaves out.
    mz_zip_archive zip{};
    CHECK(mz_zip_reader_init_file(&zip, target.string().c_str(), 0) != 0);
    CHECK_EQ(mz_zip_reader_get_num_files(&zip), mz_uint{3});
    std::set<std::string> names;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); ++i) {
        mz_zip_archive_file_stat stat;
        CHECK(mz_zip_reader_file_stat(&zip, i, &stat) != 0);
        names.insert(stat.m_filename);
    }
    CHECK(names.count("index.html") == 1 && names.count("css/style.css") == 1 && names.count("empty.txt") == 1);
    std::size_t size = 0;
    void*       page = mz_zip_reader_extract_file_to_heap(&zip, "index.html", &size, 0);
    CHECK(page != nullptr);
    if (page != nullptr) {
        const std::string text(static_cast<const char*>(page), size);
        CHECK(text.rfind("<h1>Hi</h1>\n", 0) == 0);
        CHECK_EQ(text.size(), std::size_t{12 + 5000});
        mz_free(page);
    }
    CHECK(mz_zip_validate_archive(&zip, 0) != 0);
    mz_zip_reader_end(&zip);

    // Named as the build, safe for a file name.
    CHECK_EQ(shelf::archive_name("My site: v2?"), std::string("My site- v2-.zip"));
    CHECK_EQ(shelf::archive_name(""), std::string("build.zip"));
    // An empty build is not saved.
    const std::filesystem::path empty = temp.path() / "empty";
    std::filesystem::create_directories(empty);
    CHECK(!shelf::save_archive(empty, temp.path() / "empty.zip").empty());
}

TEST(an_archive_keeps_empty_folders_times_to_the_second_and_what_deflate_cannot_shrink) {
    const TempDir temp;
    const std::filesystem::path build = temp.path() / "site";
    std::filesystem::create_directories(build / "uploads");                         // empty
    std::filesystem::create_directories(build / "vendor" / "node_modules" / "x");   // only what is left out
    std::filesystem::create_directories(build / "css");
    const auto binary = std::ios::binary;
    std::ofstream(build / "css" / "style.css", binary) << "body { color: red; }\n";
    // Bytes deflate cannot make smaller, as a picture's or a film's are.
    std::string noise(300000, '\0');
    std::uint32_t seed = 12345;
    for (char& c : noise) {
        seed = seed * 1664525U + 1013904223U;
        c    = static_cast<char>(seed >> 24);
    }
    std::ofstream(build / "noise.bin", binary) << noise;
    // Written on the second: stored on it, not two seconds before.
    std::tm parts{};
    parts.tm_year = 2026 - 1900;
    parts.tm_mon  = 0;
    parts.tm_mday = 2;
    parts.tm_hour = 12;
    parts.tm_isdst = -1;
    const std::time_t noon = std::mktime(&parts);
    const auto        noon_file = std::filesystem::file_time_type::clock::now()
                           + std::chrono::duration_cast<std::filesystem::file_time_type::duration>(
                                 std::chrono::system_clock::from_time_t(noon) - std::chrono::system_clock::now());
    std::filesystem::last_write_time(build / "css" / "style.css", noon_file);

    const std::filesystem::path target = temp.path() / "site.zip";
    CHECK_EQ(shelf::save_archive(build, target), std::string());
    mz_zip_archive zip{};
    CHECK(mz_zip_reader_init_file(&zip, target.string().c_str(), 0) != 0);
    std::map<std::string, mz_zip_archive_file_stat> stats;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip); ++i) {
        mz_zip_archive_file_stat stat;
        CHECK(mz_zip_reader_file_stat(&zip, i, &stat) != 0);
        stats[stat.m_filename] = stat;
    }
    // The empty folder, and the one whose only content is left out; not the
    // folders that have files in them, nor what is left out.
    CHECK(stats.count("uploads/") == 1 && stats["uploads/"].m_is_directory);
    CHECK(stats.count("vendor/") == 1);
    CHECK(stats.count("css/") == 0);
    CHECK(stats.count("vendor/node_modules/") == 0);
    CHECK(stats.count("css/style.css") == 1);
    // The time as the central directory has it (miniz is built without its
    // time functions): noon to the second, on the day it was set to.
    {
        std::ifstream in(target, std::ios::binary);
        const std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        const std::string record = std::string("PK\x01\x02", 4);
        std::size_t       at     = raw.find(record);
        while (at != std::string::npos && raw.compare(at + 46, 13, "css/style.css") != 0) {
            at = raw.find(record, at + 4);
        }
        CHECK(at != std::string::npos);
        if (at != std::string::npos) {
            const auto u16 = [&raw](std::size_t i) {
                return static_cast<unsigned>(static_cast<unsigned char>(raw[i]))
                     | (static_cast<unsigned>(static_cast<unsigned char>(raw[i + 1])) << 8);
            };
            const unsigned time = u16(at + 12);
            const unsigned date = u16(at + 14);
            CHECK_EQ(time >> 11, 12U);
            CHECK_EQ((time >> 5) & 63U, 0U);
            CHECK_EQ((time & 31U) * 2, 0U);
            CHECK_EQ((date >> 9) + 1980, 2026U);
            CHECK_EQ((date >> 5) & 15U, 1U);
            CHECK_EQ(date & 31U, 2U);
        }
    }
    // Stored as it is, and whole.
    CHECK(stats.count("noise.bin") == 1 && stats["noise.bin"].m_method == 0);
    std::size_t size  = 0;
    void*       bytes = mz_zip_reader_extract_file_to_heap(&zip, "noise.bin", &size, 0);
    CHECK(bytes != nullptr && size == noise.size()
          && std::string(static_cast<const char*>(bytes), size) == noise);
    mz_free(bytes);
    CHECK(mz_zip_validate_archive(&zip, 0) != 0);
    mz_zip_reader_end(&zip);
    // Nothing left beside it.
    CHECK(!std::filesystem::exists(temp.path() / "site.zip.part"));
}

TEST(a_large_file_goes_into_an_archive_a_piece_at_a_time) {
#if defined(_WIN32)
    std::printf("      (measured where getrusage is: Linux and macOS)\n");
#else
    // Hundreds of megabytes on disk and read back: only when asked for.
    const char* const wanted = std::getenv("CRUCIBLE_TEST_BIG");
    if (wanted == nullptr || *wanted == '\0') {
        std::printf("      (set CRUCIBLE_TEST_BIG to write 600 MB and check the archive holds none of it in memory)\n");
        return;
    }
    const TempDir temp;
    const std::filesystem::path build = temp.path() / "big";
    std::filesystem::create_directories(build);
    {
        std::ofstream noise(build / "film.bin", std::ios::binary);
        std::ofstream zeros(build / "zeros.bin", std::ios::binary);
        std::string   piece(std::size_t{1} << 20, '\0');
        std::uint32_t seed = 7;
        for (int mb = 0; mb < 300; ++mb) {
            for (char& c : piece) {
                seed = seed * 1664525U + 1013904223U;
                c    = static_cast<char>(seed >> 24);
            }
            noise.write(piece.data(), static_cast<std::streamsize>(piece.size()));
            const std::string nothing(piece.size(), '\0');
            zeros.write(nothing.data(), static_cast<std::streamsize>(nothing.size()));
        }
    }
    rusage before{};
    getrusage(RUSAGE_SELF, &before);
    CHECK_EQ(shelf::save_archive(build, temp.path() / "big.zip"), std::string());
    rusage after{};
    getrusage(RUSAGE_SELF, &after);
    // ru_maxrss: kilobytes on Linux, bytes on a Mac.
#if defined(__APPLE__)
    const long grew_mb = (after.ru_maxrss - before.ru_maxrss) >> 20;
#else
    const long grew_mb = (after.ru_maxrss - before.ru_maxrss) >> 10;
#endif
    std::printf("      peak grew by %ld MB for 600 MB in\n", grew_mb);
    CHECK(grew_mb < 64);
    mz_zip_archive zip{};
    CHECK(mz_zip_reader_init_file(&zip, (temp.path() / "big.zip").string().c_str(), 0) != 0);
    CHECK_EQ(mz_zip_reader_get_num_files(&zip), mz_uint{2});
    CHECK(mz_zip_validate_archive(&zip, 0) != 0);
    mz_zip_reader_end(&zip);
#endif
}

TEST(a_copy_saved_over_a_file_leaves_it_whole_when_it_cannot_finish) {
    const TempDir temp;
    std::ofstream(temp.path() / "new.txt", std::ios::binary) << "the new words";
    std::ofstream(temp.path() / "kept.txt", std::ios::binary) << "the words that were there";
    // Saved over: the new words, and no part file left.
    CHECK_EQ(shelf::save_copy(temp.path() / "new.txt", temp.path() / "kept.txt"), std::string());
    std::ifstream in(temp.path() / "kept.txt", std::ios::binary);
    CHECK_EQ(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()),
             std::string("the new words"));
    CHECK(!std::filesystem::exists(temp.path() / "kept.txt.part"));
    // A copy that cannot be made says so and leaves nothing.
    CHECK(!shelf::save_copy(temp.path() / "missing.txt", temp.path() / "other.txt").empty());
    CHECK(!std::filesystem::exists(temp.path() / "other.txt"));
    CHECK(!std::filesystem::exists(temp.path() / "other.txt.part"));
}

TEST(the_shelf_viewer_is_told_how_to_show_each_kind_of_thing) {
    const TempDir temp;
    const std::filesystem::path root = temp.path();
    {
        std::ofstream(root / "notes.md", std::ios::binary) << "# Plan\n\nSome *words*.\n";
        std::ofstream(root / "report.pdf", std::ios::binary) << "%PDF-1.4\n%%EOF\n";
        std::ofstream(root / "clip.mp4", std::ios::binary) << std::string(10, '\0');
        std::ofstream(root / "blob.bin", std::ios::binary) << std::string("\x00\x01\x02", 3);
    }
    struct Host : api::Host {
        std::filesystem::path root;
        std::filesystem::path project_root() const override { return root; }
    } host;
    host.root = root;
    api::Surface surface(host);
    const auto ask = [&surface](const nlohmann::json& request) {
        return nlohmann::json::parse(surface.handle(request.dump()));
    };
    const auto view = [&ask](const std::string& path) {
        return ask({{"id", 1}, {"method", "shelf.view"}, {"params", {{"path", path}}}})["result"];
    };
    const nlohmann::json notes = view("notes.md");
    CHECK_EQ(notes.value("show", std::string()), std::string("text"));
    CHECK_EQ(notes.value("language", std::string()), std::string("md"));
    CHECK(notes.value("text", std::string()).find("# Plan") != std::string::npos);
    CHECK_EQ(view("report.pdf").value("show", std::string()), std::string("pdf"));
    CHECK_EQ(view("report.pdf").value("mime", std::string()), std::string("application/pdf"));
    CHECK_EQ(view("clip.mp4").value("show", std::string()), std::string("video"));
    CHECK_EQ(view("blob.bin").value("show", std::string()), std::string("none"));
    // Outside the project is not there, whatever the path says.
    const nlohmann::json outside =
        ask({{"id", 1}, {"method", "shelf.view"}, {"params", {{"path", "../../etc/passwd"}}}});
    CHECK(outside["ok"] == false);

    // The bytes, in pieces put together, are the file.
    const nlohmann::json bytes = ask({{"id", 1}, {"method", "shelf.bytes"}, {"params", {{"path", "report.pdf"}}}});
    CHECK(bytes["ok"] == true);
    std::string decoded;
    CHECK(format::from_base64(bytes["result"].value("data", std::string()), decoded));
    CHECK_EQ(decoded, std::string("%PDF-1.4\n%%EOF\n"));
    CHECK(bytes["result"].value("done", false));
}
