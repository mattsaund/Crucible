// SPDX-License-Identifier: MIT
//
// See zip.hpp. The format is PKWARE's APPNOTE: a local header before each
// file's bytes, a central directory after all of them that says where each
// one is, and a record at the very end that says where the directory is.
//
// Each file goes in a piece at a time, through miniz's deflate as a stream,
// and its local header is written first with what is known and filled in
// once the file is through: a build can hold a film or a model of a few
// gigabytes, and holding one whole in memory, twice, next to a loaded model
// was the way to run a machine out of it.
#include "crucible/util/zip.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <memory>
#include <stdexcept>

#include <miniz.h>

namespace crucible::util::zip {
namespace {

void put16(std::string& out, std::uint32_t value) {
    out += static_cast<char>(value & 0xFFU);
    out += static_cast<char>((value >> 8) & 0xFFU);
}

void put32(std::string& out, std::uint32_t value) {
    put16(out, value & 0xFFFFU);
    put16(out, (value >> 16) & 0xFFFFU);
}

/// When `file` was last written, as the two 16-bit fields an archive keeps
/// it in: the time to two seconds, and the date from 1980 to 2107. Local
/// time, which is what every archive program shows.
void dos_time(const std::filesystem::path& file, std::uint32_t& time, std::uint32_t& date) {
    std::error_code ec;
    const auto      written = std::filesystem::last_write_time(file, ec);
    std::time_t     when    = std::time(nullptr);
    if (!ec) {
        // file_time_type's clock is not the system's everywhere, and
        // clock_cast is not in every standard library yet: measured against
        // both clocks' now instead, each read once and in this order, and
        // rounded to the second, so a file written on the second is not
        // stored a second before it.
        const auto file_now   = std::filesystem::file_time_type::clock::now();
        const auto system_now = std::chrono::system_clock::now();
        const auto system =
            system_now + std::chrono::duration_cast<std::chrono::system_clock::duration>(written - file_now);
        when = std::chrono::system_clock::to_time_t(system + std::chrono::milliseconds(500));
    }
    // Two seconds at a time: an odd second goes up to the next, as Info-ZIP
    // stores it.
    when += when % 2 != 0 ? 1 : 0;
    std::tm parts{};
#if defined(_WIN32)
    localtime_s(&parts, &when);
#else
    localtime_r(&when, &parts);
#endif
    const int year = parts.tm_year + 1900;
    if (year < 1980) {
        // The first moment an archive can say.
        time = 0;
        date = (1U << 5) | 1U;
        return;
    }
    if (year > 2107) {
        time = (23U << 11) | (59U << 5) | 29U;
        date = (127U << 9) | (12U << 5) | 31U;
        return;
    }
    time = static_cast<std::uint32_t>((parts.tm_hour << 11) | (parts.tm_min << 5) | (parts.tm_sec / 2));
    date = static_cast<std::uint32_t>(((year - 1980) << 9) | ((parts.tm_mon + 1) << 5) | parts.tm_mday);
}

/// Past this, sizes and offsets need zip64.
constexpr std::uint64_t kMost = 0xFFFFFFFFULL;

/// How much of a file is read at a time.
constexpr std::size_t kPiece = std::size_t{1} << 20;

/// Whether `name` is a kind of file that is compressed already, or that
/// deflate does nothing for: pictures, recordings, films, archives, models.
bool packed_already(const std::string& name) {
    const std::size_t dot = name.rfind('.');
    if (dot == std::string::npos) {
        return false;
    }
    std::string ext = name.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const char* one : {"png", "jpg", "jpeg", "gif", "webp", "avif", "heic", "mp3", "m4a", "aac", "ogg", "opus",
                            "flac", "mp4", "m4v", "mov", "webm", "mkv", "zip", "gz", "tgz", "bz2", "xz", "7z", "zst",
                            "jar", "whl", "apk", "docx", "xlsx", "pptx", "woff", "woff2", "gguf", "safetensors"}) {
        if (ext == one) {
            return true;
        }
    }
    return false;
}

/// The Unix mode a file goes in with. Windows has none to tell: every file
/// there reads as writable by everybody, and an archive saying so makes
/// every file executable where it is unpacked.
std::uint32_t mode_of(const Entry& entry) {
#if defined(_WIN32)
    const std::string& name = entry.name;
    return name.size() > 3 && name.compare(name.size() - 3, 3, ".sh") == 0 ? 0755U : 0644U;
#else
    std::error_code ec;
    const auto      perms = static_cast<std::uint32_t>(std::filesystem::status(entry.file, ec).permissions()) & 0777U;
    return ec ? 0644U : perms;
#endif
}

/// What deflate writes, straight into the archive, counted.
struct Sink {
    std::ofstream* out     = nullptr;
    std::uint64_t  written = 0;
};

mz_bool to_sink(const void* data, int size, void* user) {
    auto* const sink = static_cast<Sink*>(user);
    sink->out->write(static_cast<const char*>(data), size);
    sink->written += static_cast<std::uint64_t>(size);
    return sink->out->good() ? MZ_TRUE : MZ_FALSE;
}

/// The local header and the central directory's record of one entry, from
/// the same fields.
struct Fields {
    std::uint32_t method     = 0;
    std::uint32_t time       = 0;
    std::uint32_t date       = 0;
    std::uint32_t crc        = 0;
    std::uint64_t packed     = 0;
    std::uint64_t size       = 0;
    std::uint32_t attributes = 0;   ///< external: the Unix mode in the high half
};

std::string local_header(const std::string& name, const Fields& f) {
    std::string head;
    put32(head, 0x04034b50U);
    put16(head, 20);        // version needed: deflate
    put16(head, 0x0800U);   // the name is UTF-8
    put16(head, f.method);
    put16(head, f.time);
    put16(head, f.date);
    put32(head, f.crc);
    put32(head, static_cast<std::uint32_t>(f.packed));
    put32(head, static_cast<std::uint32_t>(f.size));
    put16(head, static_cast<std::uint32_t>(name.size()));
    put16(head, 0);         // no extra field
    head += name;
    return head;
}

void directory_record(std::string& directory, const std::string& name, const Fields& f, std::uint64_t offset) {
    // Made on Unix (3), so the permissions in the high half of the external
    // attributes are read: a script stays executable.
    put32(directory, 0x02014b50U);
    put16(directory, (3U << 8) | 20U);
    put16(directory, 20);
    put16(directory, 0x0800U);
    put16(directory, f.method);
    put16(directory, f.time);
    put16(directory, f.date);
    put32(directory, f.crc);
    put32(directory, static_cast<std::uint32_t>(f.packed));
    put32(directory, static_cast<std::uint32_t>(f.size));
    put16(directory, static_cast<std::uint32_t>(name.size()));
    put16(directory, 0);    // extra
    put16(directory, 0);    // comment
    put16(directory, 0);    // disk
    put16(directory, 0);    // internal attributes
    put32(directory, f.attributes);
    put32(directory, static_cast<std::uint32_t>(offset));
    directory += name;
}

/// A local header's fields that are known only once the file is through:
/// how it was stored, its CRC, and both its sizes.
void fill_in(std::ofstream& out, std::uint64_t header_at, const Fields& f) {
    std::string method;
    put16(method, f.method);
    std::string rest;
    put32(rest, f.crc);
    put32(rest, static_cast<std::uint32_t>(f.packed));
    put32(rest, static_cast<std::uint32_t>(f.size));
    out.seekp(static_cast<std::streamoff>(header_at + 8));
    out.write(method.data(), static_cast<std::streamsize>(method.size()));
    out.seekp(static_cast<std::streamoff>(header_at + 14));
    out.write(rest.data(), static_cast<std::streamsize>(rest.size()));
}

/// The file's bytes as they are, from its start, through the CRC. What was
/// read, or nothing with `error` set.
std::uint64_t store(std::ifstream& in, std::ofstream& out, std::vector<char>& piece, std::uint32_t& crc) {
    in.clear();
    in.seekg(0);
    crc               = MZ_CRC32_INIT;
    std::uint64_t got = 0;
    while (in) {
        in.read(piece.data(), static_cast<std::streamsize>(piece.size()));
        const std::streamsize n = in.gcount();
        if (n <= 0) {
            break;
        }
        crc = static_cast<std::uint32_t>(mz_crc32(crc, reinterpret_cast<const unsigned char*>(piece.data()),
                                                  static_cast<std::size_t>(n)));
        out.write(piece.data(), n);
        got += static_cast<std::uint64_t>(n);
    }
    return got;
}

std::string write_into(std::ofstream& out, const std::vector<Entry>& entries) {
    std::string       directory;
    std::uint64_t     offset = 0;
    std::vector<char> piece(kPiece);
    std::size_t       count = 0;
    for (const Entry& entry : entries) {
        if (entry.directory) {
            // A folder with nothing else in the archive under it, which would
            // otherwise not be there at all.
            const std::string name = entry.name + "/";
            Fields            f;
            dos_time(entry.file, f.time, f.date);
            f.attributes = ((0040000U | 0755U) << 16) | 0x10U;   // a directory, to Unix and to DOS
            const std::string head = local_header(name, f);
            out.write(head.data(), static_cast<std::streamsize>(head.size()));
            directory_record(directory, name, f, offset);
            offset += head.size();
            ++count;
            continue;
        }
        // Measured before it is read: a model in a project is tens of
        // gigabytes, and is refused here rather than read first.
        std::error_code      measured;
        const std::uintmax_t size = std::filesystem::file_size(entry.file, measured);
        std::error_code      there;
        if (measured && !std::filesystem::exists(entry.file, there)) {
            continue;   // gone since the folder was read: a file a build tool made and took away
        }
        if (!measured && (size >= kMost || offset + size >= kMost)) {
            return "larger than 4 GB";
        }
        std::ifstream in(entry.file, std::ios::binary);
        if (!in) {
            if (!std::filesystem::exists(entry.file, there)) {
                continue;
            }
            return "could not read " + entry.file.string();
        }

        Fields f;
        dos_time(entry.file, f.time, f.date);
        f.attributes = (0100000U | mode_of(entry)) << 16;   // a regular file, and its mode
        const bool          deflate   = !measured && size > 0 && !packed_already(entry.name);
        const std::uint64_t header_at = offset;
        f.method                      = deflate ? 8 : 0;
        const std::string head        = local_header(entry.name, f);
        out.write(head.data(), static_cast<std::streamsize>(head.size()));
        const std::uint64_t data_at = header_at + head.size();

        if (deflate) {
            // Raw deflate, the kind an archive holds: no zlib header around it.
            const std::unique_ptr<tdefl_compressor, void (*)(tdefl_compressor*)> compressor(
                tdefl_compressor_alloc(), &tdefl_compressor_free);
            if (!compressor) {
                return "out of memory";
            }
            Sink sink{&out, 0};
            tdefl_init(compressor.get(), &to_sink, &sink, TDEFL_DEFAULT_MAX_PROBES);
            std::uint32_t crc = MZ_CRC32_INIT;
            std::uint64_t got = 0;
            while (in) {
                in.read(piece.data(), static_cast<std::streamsize>(piece.size()));
                const std::streamsize n = in.gcount();
                if (n <= 0) {
                    break;
                }
                crc = static_cast<std::uint32_t>(mz_crc32(crc, reinterpret_cast<const unsigned char*>(piece.data()),
                                                          static_cast<std::size_t>(n)));
                got += static_cast<std::uint64_t>(n);
                if (tdefl_compress_buffer(compressor.get(), piece.data(), static_cast<std::size_t>(n), TDEFL_NO_FLUSH)
                    != TDEFL_STATUS_OKAY) {
                    return "could not write " + entry.name;
                }
            }
            if (in.bad()) {
                return "could not read " + entry.file.string();
            }
            if (tdefl_compress_buffer(compressor.get(), nullptr, 0, TDEFL_FINISH) != TDEFL_STATUS_DONE) {
                return "could not write " + entry.name;
            }
            f.crc    = crc;
            f.size   = got;
            f.packed = sink.written;
            if (f.packed >= f.size) {
                // Deflating made it no smaller: its bytes as they are,
                // written over what deflate wrote.
                out.seekp(static_cast<std::streamoff>(data_at));
                f.method = 0;
                f.size   = store(in, out, piece, f.crc);
                f.packed = f.size;
            }
        } else {
            f.size   = store(in, out, piece, f.crc);
            f.packed = f.size;
        }
        if (in.bad() || !out) {
            return "could not write " + entry.name;
        }
        // A file that grew past the limit while it was read.
        if (f.size >= kMost || data_at + f.packed >= kMost) {
            return "larger than 4 GB";
        }
        fill_in(out, header_at, f);
        offset = data_at + f.packed;
        out.seekp(static_cast<std::streamoff>(offset));
        directory_record(directory, entry.name, f, header_at);
        ++count;
    }
    if (count == 0) {
        return "there is nothing in it to save";
    }
    if (offset + directory.size() >= kMost) {
        return "larger than 4 GB";
    }
    std::string end;
    put32(end, 0x06054b50U);
    put16(end, 0);   // this disk
    put16(end, 0);   // the disk the directory starts on
    put16(end, static_cast<std::uint32_t>(count));
    put16(end, static_cast<std::uint32_t>(count));
    put32(end, static_cast<std::uint32_t>(directory.size()));
    put32(end, static_cast<std::uint32_t>(offset));
    put16(end, 0);   // no comment
    out.write(directory.data(), static_cast<std::streamsize>(directory.size()));
    out.write(end.data(), static_cast<std::streamsize>(end.size()));
    return out ? std::string() : std::string("could not finish writing it");
}

}  // namespace

std::string write(const std::filesystem::path& target, const std::vector<Entry>& entries) {
    if (entries.size() > 0xFFFFU) {
        return "more than 65535 files";
    }
    std::filesystem::path partial = target;
    partial += ".part";
    std::ofstream out(partial, std::ios::binary | std::ios::trunc);
    if (!out) {
        return "could not write " + partial.string();
    }
    // Whatever stops it, a refusal or a throw, takes the unfinished file away.
    std::string why;
    try {
        why = write_into(out, entries);
    } catch (const std::exception& e) {
        why = e.what();
    }
    std::uint64_t length = 0;
    if (why.empty()) {
        length = static_cast<std::uint64_t>(out.tellp());
    }
    out.close();
    if (why.empty() && !out) {
        why = "could not finish writing " + partial.string();
    }
    std::error_code ec;
    if (why.empty()) {
        // A file stored after deflate made it larger leaves deflate's longer
        // attempt past the end when it is the last: cut back to the archive.
        std::filesystem::resize_file(partial, length, ec);
        if (!ec) {
            std::filesystem::rename(partial, target, ec);
        }
        if (ec) {
            why = "could not put it at " + target.string() + ": " + ec.message();
        }
    }
    if (!why.empty()) {
        std::error_code ignored;
        std::filesystem::remove(partial, ignored);
    }
    return why;
}

}  // namespace crucible::util::zip
