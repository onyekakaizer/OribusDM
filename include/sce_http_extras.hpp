/* OribusDM - PS4 download manager
 * sce_http_extras.hpp - libSceHttp entry points the OpenOrbis header stubs out.
 *
 * orbis/Http.h declares sceHttpSetResponseHeaderMaxSize() as a parameterless
 * "void" placeholder, so it cannot be called through the SDK header even though
 * the firmware exports the real function. The declaration lives in a dedicated
 * translation unit with the correct prototype.
 */
#ifndef ORIBUS_SCE_HTTP_EXTRAS_HPP
#define ORIBUS_SCE_HTTP_EXTRAS_HPP

#include <cstddef>
#include <cstdint>

namespace oribus {

// Raises the response-header limit for one template. libSceHttp defaults to a
// ~4 KiB buffer and fails redirects with 0x80431073
// (SCE_HTTP_ERROR_TOO_LARGE_RESPONSE_HEADER) when a CDN sends more.
int32_t set_response_header_max_size(int32_t template_id, size_t max_bytes);

// Receive timeout for one template/connection/request, in microseconds.
// A pure hint: the caller logs the return code and never treats a failure as
// fatal, because the template stays fully usable on the library default.
int32_t set_recv_timeout(int32_t template_id, uint32_t usec);

// Receive block / window hint for one template. This is the libSceHttp-exposed
// equivalent of SO_RCVBUF: the firmware owns the actual socket descriptor, so
// the only supported way to ask for a larger in-flight window is to size the
// library's receive block. A rejected value leaves the default in place.
int32_t set_recv_block_size(int32_t template_id, uint32_t block_size);

} // namespace oribus

#endif // ORIBUS_SCE_HTTP_EXTRAS_HPP
