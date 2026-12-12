/* OribusDM - PS4 download manager
 * archive_extractor.cpp - streaming ZIP extraction with zip-slip protection.
 */
#include "archive_extractor.hpp"

#include "oribus.hpp"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <fcntl.h>
#include <unistd.h>

#define MINIZ_IMPLEMENTATION
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-W#pragma-messages"
#include "miniz.h"
#pragma clang diagnostic pop

namespace oribus {
namespace {

// miniz entry names use '/'; reject anything that could escape the target.
bool is_safe_relative_path(const std::string &path)
{
    if (path.empty())
        return false;
    if (path[0] == '/')
        return false;

    size_t index = 0;
    while (index <= path.size())
    {
        const size_t slash = path.find('/', index);
        const std::string part = path.substr(index, (slash == std::string::npos ? path.size() : slash) - index);

        if (part == "..")
            return false;
        if (part.find(':') != std::string::npos)
            return false;

        if (slash == std::string::npos)
            break;
        index = slash + 1;
    }
    return true;
}

struct ExtractContext
{
    FILE *file = nullptr;
    uint64_t written = 0;
    bool failed = false;
};

size_t write_callback(void *opaque, mz_uint64 file_ofs, const void *buffer, size_t length)
{
    ExtractContext *context = static_cast<ExtractContext *>(opaque);
    if (!context || !context->file)
        return 0;

    if (fseeko(context->file, static_cast<off_t>(file_ofs), SEEK_SET) != 0)
    {
        context->failed = true;
        return 0;
    }

    if (fwrite(buffer, 1, length, context->file) != length)
    {
        context->failed = true;
        return 0;
    }

    context->written += length;
    // miniz compares the callback result against the number of bytes handed
    // over, so return the byte count rather than a boolean.
    return length;
}

} // namespace

ArchiveKind detect_archive(const std::string &path)
{
    // Extension first (cheap and matches what the user sees).
    if (ends_with_ci(path, ".zip"))
        return ArchiveKind::Zip;
    if (ends_with_ci(path, ".rar"))
        return ArchiveKind::Rar;
    if (ends_with_ci(path, ".7z"))
        return ArchiveKind::SevenZip;

    // Magic bytes as a fallback.
    FILE *file = fopen(path.c_str(), "rb");
    if (!file)
        return ArchiveKind::Unknown;

    unsigned char magic[4] = {0, 0, 0, 0};
    const size_t read = fread(magic, 1, sizeof(magic), file);
    fclose(file);

    if (read >= 4 && magic[0] == 'P' && magic[1] == 'K' &&
        (magic[2] == 0x03 || magic[2] == 0x05 || magic[2] == 0x07))
        return ArchiveKind::Zip;
    if (read >= 4 && magic[0] == 'R' && magic[1] == 'a' && magic[2] == 'r' && magic[3] == '!')
        return ArchiveKind::Rar;
    if (read >= 2 && magic[0] == '7' && magic[1] == 'z')
        return ArchiveKind::SevenZip;

    return ArchiveKind::Unknown;
}

const char *archive_kind_name(ArchiveKind kind)
{
    switch (kind)
    {
    case ArchiveKind::Zip:      return "ZIP";
    case ArchiveKind::Rar:      return "RAR";
    case ArchiveKind::SevenZip: return "7z";
    case ArchiveKind::Unknown:  break;
    }
    return "unknown";
}

bool is_extractable_archive(const std::string &path)
{
    return detect_archive(path) == ArchiveKind::Zip;
}

bool extract_zip_archive(const std::string &archive_path,
                         const std::string &destination_dir,
                         ExtractStats &stats,
                         std::string &error)
{
    stats = ExtractStats();
    error.clear();

    if (!file_exists(archive_path))
    {
        error = "archive not found: " + archive_path;
        return false;
    }

    const ArchiveKind kind = detect_archive(archive_path);
    if (kind != ArchiveKind::Zip)
    {
        error = std::string("unsupported archive format: ") + archive_kind_name(kind) +
                " (only ZIP archives can be extracted on-console)";
        return false;
    }

    mz_zip_archive zip;
    memset(&zip, 0, sizeof(zip));

    if (!mz_zip_reader_init_file(&zip, archive_path.c_str(), 0))
    {
        error = "cannot open " + archive_path + " as a ZIP archive";
        return false;
    }

    if (!make_dirs(destination_dir))
    {
        mz_zip_reader_end(&zip);
        error = "cannot create " + destination_dir;
        return false;
    }

    const mz_uint entries = mz_zip_reader_get_num_files(&zip);
    ORIBUS_LOG_INFO("extracting %u entries from %s", static_cast<unsigned>(entries),
                    path_basename(archive_path).c_str());

    for (mz_uint index = 0; index < entries; ++index)
    {
        mz_zip_archive_file_stat entry;
        memset(&entry, 0, sizeof(entry));

        if (!mz_zip_reader_file_stat(&zip, index, &entry))
        {
            ++stats.skipped;
            continue;
        }

        const std::string name(entry.m_filename);
        std::string relative = name;
        while (!relative.empty() && (relative.front() == '/' || relative.front() == '\\'))
            relative.erase(relative.begin());

        if (relative.empty())
        {
            ++stats.skipped;
            continue;
        }

        if (mz_zip_reader_is_file_a_directory(&zip, index) ||
            (!relative.empty() && relative.back() == '/'))
        {
            const std::string directory = path_join(destination_dir, relative);
            if (make_dirs(directory))
                ++stats.directories;
            else
                ++stats.skipped;
            continue;
        }

        if (!is_safe_relative_path(relative))
        {
            ORIBUS_LOG_WARN("skipping unsafe archive entry: %s", name.c_str());
            ++stats.skipped;
            continue;
        }

        const std::string destination = path_join(destination_dir, relative);
        if (!make_dirs(path_dirname(destination)))
        {
            ++stats.skipped;
            continue;
        }

        FILE *output = fopen(destination.c_str(), "wb");
        if (!output)
        {
            ORIBUS_LOG_WARN("cannot create %s while extracting", destination.c_str());
            ++stats.skipped;
            continue;
        }

        ExtractContext context;
        context.file = output;

        const mz_bool ok = mz_zip_reader_extract_to_callback(
            &zip, index, write_callback, &context, 0);

        const bool flushed = fflush(output) == 0;
        fclose(output);

        if (!ok || !flushed || context.failed)
        {
            ORIBUS_LOG_WARN("failed to extract %s", relative.c_str());
            remove_file(destination);
            ++stats.skipped;
            continue;
        }

        ++stats.files;
        stats.bytes += context.written;
    }

    mz_zip_reader_end(&zip);

    ORIBUS_LOG_INFO("extracted %llu file(s), %s in %llu director(ies) into %s",
                    static_cast<unsigned long long>(stats.files),
                    format_bytes(stats.bytes).c_str(),
                    static_cast<unsigned long long>(stats.directories),
                    destination_dir.c_str());

    if (stats.files == 0 && stats.directories == 0 && entries > 0)
    {
        error = "archive contained no extractable files";
        return false;
    }

    return true;
}

} // namespace oribus
