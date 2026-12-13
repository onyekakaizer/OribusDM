/* OribusDM - PS4 download manager
 * sce_http_extras.cpp - correctly typed libSceHttp calls the SDK stubs out.
 *
 * This translation unit deliberately does not include <orbis/Http.h>: that
 * header declares sceHttpSetResponseHeaderMaxSize() and sceHttpSetRecvTimeOut()
 * as parameterless "void" placeholders, which would conflict with the real
 * firmware prototypes below.
 */
#include "sce_http_extras.hpp"

// Firmware ABI: int sceHttpSetResponseHeaderMaxSize(int id, size_t maxSize).
extern "C" int32_t sceHttpSetResponseHeaderMaxSize(int32_t template_id, size_t max_bytes);

// Firmware ABI: int sceHttpSetRecvTimeOut(int id, uint32_t usec).
extern "C" int32_t sceHttpSetRecvTimeOut(int32_t template_id, uint32_t usec);

// Firmware ABI: int sceHttpSetRecvBlockSize(int id, uint32_t blockSize).
extern "C" int32_t sceHttpSetRecvBlockSize(int32_t template_id, uint32_t block_size);

namespace oribus {

int32_t set_response_header_max_size(int32_t template_id, size_t max_bytes)
{
    return sceHttpSetResponseHeaderMaxSize(template_id, max_bytes);
}

int32_t set_recv_timeout(int32_t template_id, uint32_t usec)
{
    return sceHttpSetRecvTimeOut(template_id, usec);
}

int32_t set_recv_block_size(int32_t template_id, uint32_t block_size)
{
    return sceHttpSetRecvBlockSize(template_id, block_size);
}

} // namespace oribus
