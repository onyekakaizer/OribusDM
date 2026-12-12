/* OribusDM - PS4 download manager
 * ui.hpp - software 1080p framebuffer renderer (direct memory + sceVideoOut).
 *
 * Everything is drawn into a linear X8R8G8B8 frame buffer with the bundled
 * bitmap font, so the application needs neither SDL nor freetype at runtime.
 */
#ifndef ORIBUS_UI_HPP
#define ORIBUS_UI_HPP

#include <cstdint>
#include <string>

#include <sys/types.h>

namespace oribus {

// 0x80000000 | RGB, matching the Orbis video out pixel format used by the
// toolchain samples.
constexpr uint32_t rgba(uint32_t r, uint32_t g, uint32_t b)
{
    return 0x80000000u | ((r & 0xFF) << 16) | ((g & 0xFF) << 8) | (b & 0xFF);
}

namespace theme {
constexpr uint32_t Background   = rgba(0x0B, 0x0F, 0x16);
constexpr uint32_t Panel        = rgba(0x14, 0x1B, 0x26);
constexpr uint32_t PanelAlt     = rgba(0x1B, 0x25, 0x34);
constexpr uint32_t PanelDeep    = rgba(0x0E, 0x14, 0x1D);
constexpr uint32_t Line         = rgba(0x26, 0x32, 0x42);
constexpr uint32_t Text         = rgba(0xE8, 0xEE, 0xF7);
constexpr uint32_t TextDim      = rgba(0x8A, 0x9B, 0xB2);
constexpr uint32_t TextFaint    = rgba(0x5D, 0x6C, 0x80);
constexpr uint32_t Accent       = rgba(0x4C, 0x8D, 0xFF);
constexpr uint32_t AccentDeep   = rgba(0x2F, 0x6F, 0xE0);
constexpr uint32_t Success      = rgba(0x22, 0xC7, 0x8A);
constexpr uint32_t Warning      = rgba(0xFF, 0xB0, 0x20);
constexpr uint32_t Danger       = rgba(0xFF, 0x5F, 0x6D);
constexpr uint32_t White        = rgba(0xFF, 0xFF, 0xFF);
} // namespace theme

class Ui
{
public:
    static constexpr int kWidth = 1920;
    static constexpr int kHeight = 1080;
    static constexpr int kBuffers = 2;

    Ui();
    ~Ui();

    bool init();
    void shutdown();

    // Start a new frame (clears to `background`) and present it.
    void begin(uint32_t background = theme::Background);
    void present();

    void fill(uint32_t color);
    void rect(int x, int y, int width, int height, uint32_t color);
    void border(int x, int y, int width, int height, uint32_t color, int thickness = 2);

    void text(int x, int y, int scale, uint32_t color, const std::string &value);
    void text_right(int right_x, int y, int scale, uint32_t color, const std::string &value);
    void text_centered(int center_x, int y, int scale, uint32_t color, const std::string &value);
    void text_clipped(int x, int y, int scale, int max_width, uint32_t color, const std::string &value);
    int text_width(int scale, const std::string &value) const;
    int line_height(int scale) const;

    void progress(int x, int y, int width, int height, double fraction,
                  uint32_t fill_color, uint32_t track_color);

    int width() const { return kWidth; }
    int height() const { return kHeight; }
    bool ready() const { return ready_; }

private:
    void draw_glyph(int x, int y, int scale, uint32_t color, char ch);
    void put_pixel(int x, int y, uint32_t color);

    bool ready_ = false;
    int video_handle_ = -1;
    int active_buffer_ = 0;
    uint8_t *buffers_[kBuffers] = {nullptr, nullptr};
    uint32_t *pixels_ = nullptr;

    void *mapped_memory_ = nullptr;
    off_t direct_memory_offset_ = 0;
    size_t direct_memory_size_ = 0;

    int64_t frame_id_ = 0;
    unsigned long flip_queue_ = 0;
};

} // namespace oribus

#endif // ORIBUS_UI_HPP
