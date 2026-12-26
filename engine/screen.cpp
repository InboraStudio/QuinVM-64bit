#include "screen.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <zlib.h>

namespace qv {

bool Screen::savePng(const std::string &path, std::string &err, uint32_t atMost)
{
    std::vector<uint8_t> rows;
    uint32_t w, h;
    std::vector<uint32_t> copy;
    decltype(grab) fromCard;
    { std::lock_guard g(m); if (glShown) fromCard = grab; }
    int cw = 0, ch = 0;
    bool card = fromCard && fromCard(copy, cw, ch);
    {
        std::lock_guard g(m);
        const uint32_t *px = card ? copy.data() : pixels;
        if (!px) { err = "nothing is on the screen yet"; return false; }
        w = static_cast<uint32_t>(card ? cw : width);
        h = static_cast<uint32_t>(card ? ch : height);
        rows.resize(static_cast<size_t>(h) * (w * 3 + 1));
        uint8_t *o = rows.data();
        for (uint32_t y = 0; y < h; y++) {
            *o++ = 0;
            for (uint32_t x = 0; x < w; x++) {
                uint32_t p = px[static_cast<size_t>(y) * w + x];
                int cx = static_cast<int>(x) - cursor.x + cursor.hotX, cy = static_cast<int>(y) - cursor.y + cursor.hotY;
                if (!cursor.argb.empty() && cx >= 0 && cy >= 0 && cx < 64 && cy < 64) {
                    uint32_t c = cursor.argb[static_cast<size_t>(cy) * 64 + static_cast<size_t>(cx)], a = c >> 24, r = 0;
                    for (int s = 0; s < 24; s += 8) r |= ((((c >> s) & 255) * a + ((p >> s) & 255) * (255 - a)) / 255) << s;
                    p = r;
                }
                *o++ = static_cast<uint8_t>(p >> 16); *o++ = static_cast<uint8_t>(p >> 8); *o++ = static_cast<uint8_t>(p);
            }
        }
    }
    if (atMost && w > atMost) {
        uint32_t sw = atMost, sh = std::max<uint32_t>(1, static_cast<uint32_t>(static_cast<uint64_t>(h) * atMost / w));
        std::vector<uint8_t> small(static_cast<size_t>(sh) * (sw * 3 + 1));
        for (uint32_t y = 0; y < sh; y++)
            for (uint32_t x = 0; x < sw; x++) {
                uint32_t x0 = x * w / sw, x1 = std::max(x0 + 1, (x + 1) * w / sw), y0 = y * h / sh, y1 = std::max(y0 + 1, (y + 1) * h / sh), sum[3] = {};
                for (uint32_t v = y0; v < y1; v++)
                    for (uint32_t u = x0; u < x1; u++)
                        for (int k = 0; k < 3; k++) sum[k] += rows[static_cast<size_t>(v) * (w * 3 + 1) + 1 + u * 3 + static_cast<size_t>(k)];
                for (int k = 0; k < 3; k++) small[static_cast<size_t>(y) * (sw * 3 + 1) + 1 + x * 3 + static_cast<size_t>(k)] = static_cast<uint8_t>(sum[k] / ((x1 - x0) * (y1 - y0)));
            }
        rows = std::move(small);
        w = sw;
        h = sh;
    }
    uLongf n = compressBound(rows.size());
    std::vector<uint8_t> z(n);
    if (compress2(z.data(), &n, rows.data(), rows.size(), 1) != Z_OK) { err = "the picture could not be compressed"; return false; }
    std::string part = path + ".part";
    FILE *f = fopen(part.c_str(), "wb");
    if (!f) { err = path + ": " + strerror(errno); return false; }
    auto be = [](uint8_t *p, uint32_t v) { p[0] = static_cast<uint8_t>(v >> 24); p[1] = static_cast<uint8_t>(v >> 16); p[2] = static_cast<uint8_t>(v >> 8); p[3] = static_cast<uint8_t>(v); };
    auto chunk = [&](const char *type, const uint8_t *d, size_t len) {
        uint8_t b[4];
        be(b, static_cast<uint32_t>(len));
        fwrite(b, 1, 4, f);
        fwrite(type, 1, 4, f);
        if (len) fwrite(d, 1, len, f);
        auto c = crc32(0, reinterpret_cast<const Bytef *>(type), 4);
        if (len) c = crc32(c, d, static_cast<uInt>(len));
        be(b, static_cast<uint32_t>(c));
        fwrite(b, 1, 4, f);
    };
    fwrite("\x89PNG\r\n\x1a\n", 1, 8, f);
    uint8_t head[13] = {};
    be(head, w);
    be(head + 4, h);
    head[8] = 8; head[9] = 2;
    chunk("IHDR", head, 13);
    chunk("IDAT", z.data(), n);
    chunk("IEND", nullptr, 0);
    bool ok = !ferror(f);
    if (fclose(f) || !ok || rename(part.c_str(), path.c_str())) { err = path + " could not be written"; remove(part.c_str()); return false; }
    return true;
}

} // namespace qv
