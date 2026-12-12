/* OribusDM - PS4 download manager
 * download_state.hpp - ".state" sidecar codec used for pause / resume.
 *
 * The format is line based so a half written file can never be mistaken for a
 * valid one (the magic line is checked first), and so it stays readable when
 * debugging a console over FTP:
 *
 *   ORIBUSDM-STATE 1
 *   url=https://example.com/game.pkg
 *   file=game.pkg
 *   size=42949672960
 *   ranged=1
 *   conns=8
 *   chunk0=123456
 *   ...
 */
#ifndef ORIBUS_DOWNLOAD_STATE_HPP
#define ORIBUS_DOWNLOAD_STATE_HPP

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include "oribus.hpp"

namespace oribus {

constexpr const char *kDownloadStateMagic = "ORIBUSDM-STATE 1";

struct DownloadState
{
    std::string url;
    std::string filename;
    uint64_t total = 0;
    bool ranged = false;
    int connections = 1;
    uint64_t chunk_done[kMaxConnections] = {};

    void clear()
    {
        url.clear();
        filename.clear();
        total = 0;
        ranged = false;
        connections = 1;
        for (int i = 0; i < kMaxConnections; ++i)
            chunk_done[i] = 0;
    }
};

inline bool parse_u64_dec(const std::string &text, uint64_t &value)
{
    if (text.empty())
        return false;
    errno = 0;
    char *end = nullptr;
    const unsigned long long parsed = strtoull(text.c_str(), &end, 10);
    if (errno != 0 || end == nullptr || *end != '\0')
        return false;
    value = static_cast<uint64_t>(parsed);
    return true;
}

inline std::string serialize_download_state(const DownloadState &state)
{
    std::string data;
    data.reserve(256 + sizeof(state.chunk_done) / 8);
    data += kDownloadStateMagic;
    data += '\n';
    data += "url=" + state.url + '\n';
    data += "file=" + state.filename + '\n';
    data += "size=" + std::to_string(state.total) + '\n';
    data += std::string("ranged=") + (state.ranged ? "1" : "0") + '\n';
    data += "conns=" + std::to_string(state.connections) + '\n';

    const int count = state.connections < 1
                          ? 1
                          : (state.connections > kMaxConnections ? kMaxConnections : state.connections);

    for (int i = 0; i < count; ++i)
        data += "chunk" + std::to_string(i) + "=" + std::to_string(state.chunk_done[i]) + '\n';

    return data;
}

inline bool parse_download_state(const std::string &data, DownloadState &out, std::string *error = nullptr)
{
    out.clear();

    if (!starts_with(data, kDownloadStateMagic))
    {
        if (error)
            *error = "missing ORIBUSDM-STATE header";
        return false;
    }

    bool have_chunk[kMaxConnections] = {};

    for (const std::string &raw_line : split(data, '\n'))
    {
        const std::string line = raw_line;
        if (line.empty())
            continue;

        const size_t equals = line.find('=');
        if (equals == std::string::npos)
            continue;

        const std::string key = line.substr(0, equals);
        const std::string value = line.substr(equals + 1);

        if (key == "url")
        {
            out.url = value;
        }
        else if (key == "file")
        {
            out.filename = value;
        }
        else if (key == "size")
        {
            parse_u64_dec(value, out.total);
        }
        else if (key == "ranged")
        {
            out.ranged = (value == "1");
        }
        else if (key == "conns")
        {
            uint64_t parsed = 0;
            if (parse_u64_dec(value, parsed))
                out.connections = static_cast<int>(parsed);
        }
        else if (starts_with(key, "chunk"))
        {
            uint64_t parsed = 0;
            if (!parse_u64_dec(value, parsed))
                continue;
            const int index = atoi(key.c_str() + 5);
            if (index >= 0 && index < kMaxConnections)
            {
                out.chunk_done[index] = parsed;
                have_chunk[index] = true;
            }
        }
    }

    if (out.url.empty() || !is_http_url(out.url))
    {
        if (error)
            *error = "state file has no usable URL";
        return false;
    }

    if (out.connections < 1 || out.connections > kMaxConnections)
    {
        if (error)
            *error = "state file has an invalid connection count";
        return false;
    }

    for (int i = 0; i < out.connections; ++i)
        if (!have_chunk[i])
            out.chunk_done[i] = 0;

    return true;
}

} // namespace oribus

#endif // ORIBUS_DOWNLOAD_STATE_HPP
