/* OribusDM - PS4 download manager
 * archive_extractor.hpp - dependency-free ZIP extraction built on the vendored
 *                         single-header miniz (include/miniz.h).
 *
 * Extraction is streamed entry by entry, so a 20 GB archive never has to fit
 * in memory, and every path is validated against zip-slip traversal.
 */
#ifndef ORIBUS_ARCHIVE_EXTRACTOR_HPP
#define ORIBUS_ARCHIVE_EXTRACTOR_HPP

#include <cstdint>
#include <string>

namespace oribus {

struct ExtractStats
{
    uint64_t files = 0;
    uint64_t directories = 0;
    uint64_t bytes = 0;
    uint64_t skipped = 0;
};

enum class ArchiveKind
{
    Unknown = 0,
    Zip,
    Rar,
    SevenZip
};

// Classify by extension first and magic bytes second.
ArchiveKind detect_archive(const std::string &path);
const char *archive_kind_name(ArchiveKind kind);
bool is_extractable_archive(const std::string &path);

// Extract every file of `archive_path` below `destination_dir`.
// Returns false and fills `error` when the archive is unreadable or an entry
// cannot be written. Entries that would escape `destination_dir` are skipped.
bool extract_zip_archive(const std::string &archive_path,
                         const std::string &destination_dir,
                         ExtractStats &stats,
                         std::string &error);

} // namespace oribus

#endif // ORIBUS_ARCHIVE_EXTRACTOR_HPP
