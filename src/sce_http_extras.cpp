/* OribusDM - PS4 download manager
 * sce_http_extras.cpp - correctly typed libSceHttp calls the SDK stubs out.
 *
 * This translation unit deliberately does not include <orbis/Http.h>: that
 * header declares sceHttpSetResponseHeaderMaxSize() as void(void), which would
 * conflict with the real firmware prototype below.
 */
#include "sce_http_extras.hpp"

// Firmware ABI: int sceHttpSetResponseHeaderMaxSize(int id, size_t maxSize).
extern "C" int32_t sceHttpSetResponseHeaderMaxSize(int32_t template_id, size_t max_bytes);

namespace oribus {

int32_t set_response_header_max_size(int32_t template_id, size_t max_bytes)
{
    return sceHttpSetResponseHeaderMaxSize(template_id, max_bytes);
}

} // namespace oribus
