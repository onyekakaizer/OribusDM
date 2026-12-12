/* OribusDM - PS4 download manager
 * ui.cpp - sceVideoOut frame buffer initialisation and 2D drawing.
 */
#include "ui.hpp"

#include "boot_log.hpp"
#include "font8x8.hpp"
#include "oribus.hpp"

#include <cstring>

#include <orbis/VideoOut.h>
#include <orbis/libkernel.h>

namespace oribus {
namespace {

// Pixel format: 0x80000000 | 0x10 (8-bit RGB), buffer count handled below.
constexpr uint32_t kPixelFormat = 0x80000000u;
constexpr int kDirectMemoryAlignment = 0x200000;
constexpr size_t kMinimumVideoMemory = 0x02000000; // 32 MiB

} // namespace

Ui::Ui() = default;

Ui::~Ui()
{
    shutdown();
}

bool Ui::init()
{
    if (ready_)
        return true;

    boot_log("[video] opening sceVideoOut");

    video_handle_ = sceVideoOutOpen(ORBIS_VIDEO_USER_MAIN, ORBIS_VIDEO_OUT_BUS_MAIN, 0, 0);
    boot_log_step("sceVideoOutOpen", video_handle_);
    if (video_handle_ < 0)
    {
        ORIBUS_LOG_ERROR("sceVideoOutOpen failed (0x%08X)", static_cast<unsigned>(video_handle_));
        video_handle_ = -1;
        return false;
    }

    // Flip queue is optional: present() can fall back to polling flip status.
    OrbisKernelEqueue queue = 0;
    const int32_t queue_rc = sceKernelCreateEqueue(&queue, "OribusDM flip queue");
    boot_log_note("sceKernelCreateEqueue rc=0x%08X", static_cast<unsigned>(queue_rc));
    if (queue_rc == 0)
    {
        const int32_t event_rc = sceVideoOutAddFlipEvent(queue, video_handle_, 0);
        boot_log_note("sceVideoOutAddFlipEvent rc=0x%08X", static_cast<unsigned>(event_rc));
        flip_queue_ = queue;
    }

    // Two 1920x1080 X8R8G8B8 buffers in direct memory. The PS4 requires the
    // allocation to be 2 MiB aligned; every buffer starts at a 64 KiB boundary
    // because 1920 * 1080 * 4 is a multiple of 4096, which satisfies the video
    // out pitch requirement.
    const uint64_t frame_bytes = static_cast<uint64_t>(kWidth) * static_cast<uint64_t>(kHeight) * 4ULL;
    const uint64_t required = frame_bytes * static_cast<uint64_t>(kBuffers);

    direct_memory_size_ = static_cast<size_t>(
        (required + kDirectMemoryAlignment - 1) / kDirectMemoryAlignment * kDirectMemoryAlignment);

    // The toolchain samples reserve 192 MiB for two 1080p buffers; a too-tight
    // allocation is rejected by sceVideoOutRegisterBuffers on some firmware.
    // 32 MiB is the smallest size that leaves headroom for two buffers plus
    // firmware bookkeeping.
    if (direct_memory_size_ < kMinimumVideoMemory)
        direct_memory_size_ = kMinimumVideoMemory;

    boot_log_note("frame=%llu bytes x%d, direct memory request=%llu bytes (align 0x%X)",
                  static_cast<unsigned long long>(frame_bytes), kBuffers,
                  static_cast<unsigned long long>(direct_memory_size_),
                  static_cast<unsigned>(kDirectMemoryAlignment));

    const off_t direct_size = static_cast<off_t>(sceKernelGetDirectMemorySize());
    direct_memory_offset_ = 0;

    const int32_t alloc_rc = sceKernelAllocateDirectMemory(
        0, direct_size, direct_memory_size_, kDirectMemoryAlignment, 3, &direct_memory_offset_);
    boot_log_step("sceKernelAllocateDirectMemory", alloc_rc);
    if (alloc_rc < 0)
    {
        ORIBUS_LOG_ERROR("could not allocate %llu bytes of video memory",
                         static_cast<unsigned long long>(direct_memory_size_));
        direct_memory_size_ = 0;
        shutdown();
        return false;
    }

    mapped_memory_ = nullptr;
    const int32_t map_rc = sceKernelMapDirectMemory(&mapped_memory_, direct_memory_size_, 0x33, 0,
                                                    direct_memory_offset_, kDirectMemoryAlignment);
    boot_log_step("sceKernelMapDirectMemory", map_rc);
    if (map_rc < 0)
    {
        ORIBUS_LOG_ERROR("could not map video memory");
        shutdown();
        return false;
    }

    boot_log_note("video memory mapped at %p (offset 0x%llX)",
                  mapped_memory_, static_cast<unsigned long long>(direct_memory_offset_));

    // Make sure the pitch is sane before handing the buffers to the firmware.
    if ((kWidth * 4) % 256 != 0 || (frame_bytes % 256) != 0)
    {
        boot_log_note("invalid framebuffer pitch/stride (%d x 4), aborting video init", kWidth);
        shutdown();
        return false;
    }

    uint8_t *base = static_cast<uint8_t *>(mapped_memory_);
    for (int i = 0; i < kBuffers; ++i)
        buffers_[i] = base + static_cast<size_t>(frame_bytes) * static_cast<size_t>(i);

    OrbisVideoOutBufferAttribute attribute;
    memset(&attribute, 0, sizeof(attribute));
    sceVideoOutSetBufferAttribute(&attribute, kPixelFormat, 1, 0, kWidth, kHeight, kWidth);
    boot_log_note("buffer attribute: format=0x%08X tiling=%d %dx%d pitch=%d",
                  static_cast<unsigned>(attribute.format), attribute.tmode,
                  attribute.width, attribute.height, attribute.pixelPitch);

    void *buffer_list[kBuffers] = {buffers_[0], buffers_[1]};
    const int32_t register_rc = sceVideoOutRegisterBuffers(video_handle_, 0, buffer_list, kBuffers, &attribute);
    boot_log_step("sceVideoOutRegisterBuffers", register_rc);
    if (register_rc < 0)
    {
        ORIBUS_LOG_ERROR("sceVideoOutRegisterBuffers failed");
        shutdown();
        return false;
    }

    const int32_t rate_rc = sceVideoOutSetFlipRate(video_handle_, 0);
    boot_log_step("sceVideoOutSetFlipRate", rate_rc);

    pixels_ = reinterpret_cast<uint32_t *>(buffers_[active_buffer_]);
    ready_ = true;

    boot_log_note("video output ready (%dx%d, %d buffers, pitch %d)", kWidth, kHeight, kBuffers, kWidth);
    ORIBUS_LOG_INFO("video output ready (%dx%d, %d buffers)", kWidth, kHeight, kBuffers);
    return true;
}

void Ui::shutdown()
{
    const bool registered = ready_ || (video_handle_ >= 0 && buffers_[0] != nullptr);
    ready_ = false;

    if (video_handle_ >= 0)
    {
        if (registered)
            sceVideoOutUnregisterBuffers(video_handle_, 0);
        sceVideoOutClose(video_handle_);
        video_handle_ = -1;
    }

    if (direct_memory_size_ > 0)
        sceKernelReleaseDirectMemory(direct_memory_offset_, direct_memory_size_);

    mapped_memory_ = nullptr;
    direct_memory_size_ = 0;
    direct_memory_offset_ = 0;

    pixels_ = nullptr;
    buffers_[0] = buffers_[1] = nullptr;
    flip_queue_ = 0;
}

void Ui::begin(uint32_t background)
{
    if (!ready_)
        return;

    pixels_ = reinterpret_cast<uint32_t *>(buffers_[active_buffer_]);
    fill(background);
}

void Ui::present()
{
    if (!ready_)
        return;

    const int64_t id = frame_id_++;
    sceVideoOutSubmitFlip(video_handle_, active_buffer_, ORBIS_VIDEO_OUT_FLIP_VSYNC, id);

    // Wait for the flip to land so the CPU never runs far ahead of the display.
    for (int spin = 0; spin < 8; ++spin)
    {
        OrbisVideoOutFlipStatus status;
        memset(&status, 0, sizeof(status));
        if (sceVideoOutGetFlipStatus(video_handle_, &status) == 0 && status.flipArg == id)
            break;
        sceKernelUsleep(1000);
    }

    active_buffer_ = (active_buffer_ + 1) % kBuffers;
}

void Ui::fill(uint32_t color)
{
    if (!pixels_)
        return;

    const int total = kWidth * kHeight;
    for (int i = 0; i < total; ++i)
        pixels_[i] = color;
}

void Ui::put_pixel(int x, int y, uint32_t color)
{
    if (!pixels_ || x < 0 || y < 0 || x >= kWidth || y >= kHeight)
        return;
    pixels_[y * kWidth + x] = color;
}

void Ui::rect(int x, int y, int width, int height, uint32_t color)
{
    if (!pixels_ || width <= 0 || height <= 0)
        return;

    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + width;
    int y1 = y + height;
    if (x1 > kWidth)
        x1 = kWidth;
    if (y1 > kHeight)
        y1 = kHeight;
    if (x0 >= x1 || y0 >= y1)
        return;

    for (int row = y0; row < y1; ++row)
    {
        uint32_t *line = pixels_ + row * kWidth;
        for (int column = x0; column < x1; ++column)
            line[column] = color;
    }
}

void Ui::border(int x, int y, int width, int height, uint32_t color, int thickness)
{
    if (thickness <= 0)
        return;

    rect(x, y, width, thickness, color);
    rect(x, y + height - thickness, width, thickness, color);
    rect(x, y, thickness, height, color);
    rect(x + width - thickness, y, thickness, height, color);
}

int Ui::text_width(int scale, const std::string &value) const
{
    return static_cast<int>(value.size()) * kGlyphWidth * scale;
}

int Ui::line_height(int scale) const
{
    return kGlyphHeight * scale;
}

void Ui::draw_glyph(int x, int y, int scale, uint32_t color, char ch)
{
    unsigned char code = static_cast<unsigned char>(ch);
    if (code < kGlyphFirst || code >= kGlyphFirst + kGlyphCount)
        code = '?';

    const unsigned short *rows = kGlyphData[code - kGlyphFirst];

    for (int row = 0; row < kGlyphHeight; ++row)
    {
        const unsigned short bits = rows[row];
        if (bits == 0)
            continue;

        for (int column = 0; column < kGlyphWidth; ++column)
        {
            if ((bits & (1 << (kGlyphWidth - 1 - column))) == 0)
                continue;

            const int px = x + column * scale;
            const int py = y + row * scale;

            if (scale == 1)
            {
                put_pixel(px, py, color);
            }
            else
            {
                rect(px, py, scale, scale, color);
            }
        }
    }
}

void Ui::text(int x, int y, int scale, uint32_t color, const std::string &value)
{
    if (scale <= 0)
        return;

    int cursor = x;
    for (char ch : value)
    {
        if (ch == '\n')
        {
            cursor = x;
            y += kGlyphHeight * scale + scale;
            continue;
        }
        draw_glyph(cursor, y, scale, color, ch);
        cursor += kGlyphWidth * scale;
    }
}

void Ui::text_right(int right_x, int y, int scale, uint32_t color, const std::string &value)
{
    text(right_x - text_width(scale, value), y, scale, color, value);
}

void Ui::text_centered(int center_x, int y, int scale, uint32_t color, const std::string &value)
{
    text(center_x - text_width(scale, value) / 2, y, scale, color, value);
}

void Ui::text_clipped(int x, int y, int scale, int max_width, uint32_t color, const std::string &value)
{
    if (scale <= 0 || max_width <= 0)
        return;

    const int char_width = kGlyphWidth * scale;
    int max_chars = max_width / char_width;
    if (max_chars <= 0)
        return;

    std::string output = value;
    if (static_cast<int>(output.size()) > max_chars)
    {
        if (max_chars >= 3)
            output = output.substr(0, static_cast<size_t>(max_chars - 3)) + "...";
        else
            output = output.substr(0, static_cast<size_t>(max_chars));
    }

    text(x, y, scale, color, output);
}

void Ui::progress(int x, int y, int width, int height, double fraction,
                  uint32_t fill_color, uint32_t track_color)
{
    if (fraction < 0.0)
        fraction = 0.0;
    if (fraction > 1.0)
        fraction = 1.0;

    rect(x, y, width, height, track_color);

    const int filled = static_cast<int>(static_cast<double>(width) * fraction);
    if (filled > 0)
        rect(x, y, filled, height, fill_color);
}

} // namespace oribus
