// Renders the MarstekTray app icon procedurally and writes res/app.ico
// (16, 20, 24, 32, 40, 48, 64, 256 px) plus an optional PNG preview.
//   g++ -O2 -std=c++17 tools/makeicon.cpp -o makeicon.exe
//   makeicon res/app.ico [preview.png]
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <vector>

struct C { double r, g, b, a; };
static C mix(C a, C b, double t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t}; }
static C over(C dst, C src) {  // straight-alpha src over premultiplied-ish dst (dst opaque in tile)
    double a = src.a;
    return {dst.r * (1 - a) + src.r * a, dst.g * (1 - a) + src.g * a, dst.b * (1 - a) + src.b * a,
            dst.a + a * (1 - dst.a)};
}
static C rgb(int r, int g, int b, double a = 1) { return {r / 255.0, g / 255.0, b / 255.0, a}; }

static double sdRoundBox(double px, double py, double cx, double cy, double hx, double hy, double r) {
    double qx = std::fabs(px - cx) - hx + r, qy = std::fabs(py - cy) - hy + r;
    double ox = std::max(qx, 0.0), oy = std::max(qy, 0.0);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0) - r;
}

struct P { double x, y; };
// Lightning bolt, unit coordinates (y down).
static const P kBolt[] = {{0.555, 0.215}, {0.355, 0.535}, {0.475, 0.535}, {0.415, 0.785},
                          {0.645, 0.445}, {0.520, 0.445}, {0.600, 0.215}};
static const int kBoltN = sizeof kBolt / sizeof *kBolt;

static double sdPoly(double x, double y) {
    double d = 1e9;
    bool inside = false;
    for (int i = 0, j = kBoltN - 1; i < kBoltN; j = i++) {
        P a = kBolt[j], b = kBolt[i];
        double ex = b.x - a.x, ey = b.y - a.y, wx = x - a.x, wy = y - a.y;
        double t = std::clamp((wx * ex + wy * ey) / (ex * ex + ey * ey), 0.0, 1.0);
        double dx = wx - ex * t, dy = wy - ey * t;
        d = std::min(d, dx * dx + dy * dy);
        if (((a.y > y) != (b.y > y)) && (x < (b.x - a.x) * (y - a.y) / (b.y - a.y) + a.x)) inside = !inside;
    }
    return inside ? -std::sqrt(d) : std::sqrt(d);
}

// Colour of one sample point (unit coords), N = icon size for minimum stroke widths.
static C sample(double x, double y, int N) {
    double px = 1.0 / N;
    // Small icons get a larger tile and thicker strokes.
    double tileH = N <= 24 ? 0.5 : 0.47;
    double dTile = sdRoundBox(x, y, 0.5, 0.5, tileH, tileH, 0.22);
    if (dTile > 0) return {0, 0, 0, 0};

    // Tile: diagonal navy -> teal gradient with a soft top sheen.
    double t = std::clamp((x + y) * 0.5, 0.0, 1.0);
    C c = mix(rgb(22, 30, 64), rgb(8, 118, 132), t);
    double sheen = std::clamp(1.0 - y * 2.2, 0.0, 1.0);
    c = over(c, rgb(255, 255, 255, 0.10 * sheen));
    // inner rim
    if (dTile > -std::max(0.018, 0.8 * px)) c = over(c, rgb(255, 255, 255, 0.16));

    // Battery geometry (horizontal), body + nub.
    const double bx = 0.465, by = 0.5, bhx = 0.315, bhy = 0.195, br = 0.075;
    double stroke = std::max(0.052, 1.25 * px);
    double dBody = sdRoundBox(x, y, bx, by, bhx, bhy, br);
    double dNub = sdRoundBox(x, y, bx + bhx + 0.045, by, 0.04, 0.085, 0.025);

    // Shadow under the battery.
    double sh = sdRoundBox(x, y - 0.03, bx, by, bhx, bhy, br);
    if (sh < 0.06) c = over(c, rgb(0, 0, 0, 0.28 * std::clamp(1.0 - std::max(sh, 0.0) / 0.06, 0.0, 1.0)));

    // Charge fill: inside the body, inset from the stroke, 80 % full.
    double inset = stroke + std::max(0.03, 0.9 * px);
    double dInner = sdRoundBox(x, y, bx, by, bhx - inset, bhy - inset, std::max(br - inset, 0.01));
    double left = bx - (bhx - inset), right = bx + (bhx - inset);
    double level = left + (right - left) * 0.80;
    if (dInner < 0 && x < level) {
        double u = (x - left) / (right - left);
        C fill = mix(rgb(40, 200, 110), rgb(160, 240, 70), std::clamp(u, 0.0, 1.0));
        double gloss = std::clamp((by - y) / (bhy - inset), 0.0, 1.0);
        fill = mix(fill, rgb(220, 255, 200), 0.25 * gloss * gloss);
        c = over(c, fill);
    } else if (dInner < 0) {
        c = over(c, rgb(6, 16, 34, 0.55));  // empty part of the cell
    }

    // White outline and nub.
    if (std::fabs(dBody + stroke * 0.5) < stroke * 0.5) c = over(c, rgb(245, 248, 252));
    if (dNub < 0 && dBody > 0) c = over(c, rgb(245, 248, 252));

    // Bolt: glow, dark edge, golden body with a light upper half.
    // Small sizes: shrink the bolt about the battery centre and drop its dark
    // edge, so the green charge stays readable.
    double bs = N <= 24 ? 0.72 : 1.0;
    if (N <= 20) return c;  // too small for a bolt: battery + charge only
    double dB = sdPoly(bx + (x - bx) / bs, by + (y - by) / bs) * bs;
    double edge = N <= 24 ? 0.0 : std::max(0.028, 1.0 * px);
    if (N >= 32 && dB > 0 && dB < 0.09) c = over(c, rgb(255, 220, 90, 0.35 * std::pow(1.0 - dB / 0.09, 2.0)));
    if (dB < edge) c = over(c, rgb(14, 22, 44));
    if (dB < 0) {
        double v = std::clamp((y - 0.215) / 0.57, 0.0, 1.0);
        c = over(c, mix(rgb(255, 238, 120), rgb(255, 170, 30), v));
    }
    return c;
}

static std::vector<uint8_t> render(int N) {  // BGRA, top-down, straight alpha
    const int SS = 6;
    std::vector<uint8_t> out(size_t(N) * N * 4);
    for (int y = 0; y < N; ++y)
        for (int x = 0; x < N; ++x) {
            double r = 0, g = 0, b = 0, a = 0;
            for (int sy = 0; sy < SS; ++sy)
                for (int sx = 0; sx < SS; ++sx) {
                    C c = sample((x + (sx + 0.5) / SS) / N, (y + (sy + 0.5) / SS) / N, N);
                    r += c.r * c.a; g += c.g * c.a; b += c.b * c.a; a += c.a;
                }
            uint8_t* p = &out[(size_t(y) * N + x) * 4];
            if (a > 0) { r /= a; g /= a; b /= a; }
            a /= SS * SS;
            p[0] = uint8_t(std::lround(std::clamp(b, 0.0, 1.0) * 255));
            p[1] = uint8_t(std::lround(std::clamp(g, 0.0, 1.0) * 255));
            p[2] = uint8_t(std::lround(std::clamp(r, 0.0, 1.0) * 255));
            p[3] = uint8_t(std::lround(std::clamp(a, 0.0, 1.0) * 255));
        }
    return out;
}

static void put16(std::vector<uint8_t>& v, unsigned x) { v.push_back(x & 255); v.push_back((x >> 8) & 255); }
static void put32(std::vector<uint8_t>& v, unsigned x) { put16(v, x & 0xFFFF); put16(v, x >> 16); }

static bool writeIco(const char* path, const std::vector<int>& sizes) {
    std::vector<std::vector<uint8_t>> imgs;
    for (int N : sizes) {
        std::vector<uint8_t> px = render(N), e;
        put32(e, 40); put32(e, N); put32(e, N * 2); put16(e, 1); put16(e, 32);
        put32(e, 0); put32(e, 0); put32(e, 0); put32(e, 0); put32(e, 0); put32(e, 0);
        for (int y = N - 1; y >= 0; --y) e.insert(e.end(), &px[size_t(y) * N * 4], &px[size_t(y) * N * 4] + N * 4);
        int maskRow = ((N + 31) / 32) * 4;
        e.insert(e.end(), size_t(maskRow) * N, 0);
        imgs.push_back(std::move(e));
    }
    std::vector<uint8_t> f;
    put16(f, 0); put16(f, 1); put16(f, unsigned(sizes.size()));
    unsigned off = 6 + 16 * unsigned(sizes.size());
    for (size_t i = 0; i < sizes.size(); ++i) {
        int N = sizes[i];
        f.push_back(N >= 256 ? 0 : N); f.push_back(N >= 256 ? 0 : N); f.push_back(0); f.push_back(0);
        put16(f, 1); put16(f, 32); put32(f, unsigned(imgs[i].size())); put32(f, off);
        off += unsigned(imgs[i].size());
    }
    for (auto& e : imgs) f.insert(f.end(), e.begin(), e.end());
    FILE* fp = fopen(path, "wb");
    if (!fp) return false;
    fwrite(f.data(), 1, f.size(), fp);
    fclose(fp);
    return true;
}

// ---- PNG preview (stored deflate, no zlib needed)
static uint32_t crcTab[256];
static uint32_t crc(const uint8_t* d, size_t n, uint32_t c = 0xFFFFFFFFu) {
    for (size_t i = 0; i < n; ++i) c = crcTab[(c ^ d[i]) & 255] ^ (c >> 8);
    return c;
}
static void chunk(FILE* fp, const char* type, const std::vector<uint8_t>& d) {
    uint8_t len[4] = {uint8_t(d.size() >> 24), uint8_t(d.size() >> 16), uint8_t(d.size() >> 8), uint8_t(d.size())};
    fwrite(len, 1, 4, fp);
    std::vector<uint8_t> td(type, type + 4);
    td.insert(td.end(), d.begin(), d.end());
    fwrite(td.data(), 1, td.size(), fp);
    uint32_t c = crc(td.data(), td.size()) ^ 0xFFFFFFFFu;
    uint8_t cb[4] = {uint8_t(c >> 24), uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c)};
    fwrite(cb, 1, 4, fp);
}
static void writePng(const char* path, int W, int H, const std::vector<uint8_t>& rgba) {
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crcTab[i] = c;
    }
    std::vector<uint8_t> raw;
    for (int y = 0; y < H; ++y) {
        raw.push_back(0);
        raw.insert(raw.end(), &rgba[size_t(y) * W * 4], &rgba[size_t(y) * W * 4] + W * 4);
    }
    std::vector<uint8_t> z{0x78, 0x01};
    uint32_t s1 = 1, s2 = 0;
    for (uint8_t b : raw) { s1 = (s1 + b) % 65521; s2 = (s2 + s1) % 65521; }
    for (size_t p = 0; p < raw.size(); p += 65535) {
        size_t n = std::min<size_t>(65535, raw.size() - p);
        z.push_back(p + n == raw.size() ? 1 : 0);
        put16(z, unsigned(n)); put16(z, unsigned(~n & 0xFFFF));
        z.insert(z.end(), raw.begin() + p, raw.begin() + p + n);
    }
    uint32_t ad = (s2 << 16) | s1;
    z.push_back(ad >> 24); z.push_back(ad >> 16); z.push_back(ad >> 8); z.push_back(ad);
    FILE* fp = fopen(path, "wb");
    if (!fp) return;
    const uint8_t sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
    fwrite(sig, 1, 8, fp);
    std::vector<uint8_t> ih;
    auto be32 = [&](uint32_t v) { ih.push_back(v >> 24); ih.push_back(v >> 16); ih.push_back(v >> 8); ih.push_back(v); };
    be32(W); be32(H);
    ih.insert(ih.end(), {8, 6, 0, 0, 0});
    chunk(fp, "IHDR", ih);
    chunk(fp, "IDAT", z);
    chunk(fp, "IEND", {});
    fclose(fp);
}

// Preview: 256 px, then 48/32/24/16 at 1x, then 16 and 32 magnified, on a
// light and a dark strip (like light/dark taskbars).
static void writePreview(const char* path) {
    const int W = 720, H = 560;
    std::vector<uint8_t> img(size_t(W) * H * 4);
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x) {
            uint8_t v = y < H / 2 ? 225 : 32;
            uint8_t* p = &img[(size_t(y) * W + x) * 4];
            p[0] = p[1] = p[2] = v; p[3] = 255;
        }
    auto blit = [&](int N, int ox, int oy, int scale) {
        std::vector<uint8_t> px = render(N);
        for (int y = 0; y < N * scale; ++y)
            for (int x = 0; x < N * scale; ++x) {
                const uint8_t* s = &px[(size_t(y / scale) * N + x / scale) * 4];
                uint8_t* d = &img[(size_t(oy + y) * W + ox + x) * 4];
                double a = s[3] / 255.0;
                d[0] = uint8_t(s[2] * a + d[0] * (1 - a));
                d[1] = uint8_t(s[1] * a + d[1] * (1 - a));
                d[2] = uint8_t(s[0] * a + d[2] * (1 - a));
            }
    };
    for (int half = 0; half < 2; ++half) {
        int oy = half * H / 2 + 12;
        blit(256, 12, oy, 1);
        int x = 290;
        for (int N : {48, 32, 24, 16}) { blit(N, x, oy, 1); x += N + 14; }
        blit(16, 290, oy + 70, 8);
        blit(32, 430, oy + 70, 5);
    }
    writePng(path, W, H, img);
}

int main(int argc, char** argv) {
    if (argc < 2) { fprintf(stderr, "usage: makeicon out.ico [preview.png]\n"); return 1; }
    if (!writeIco(argv[1], {16, 20, 24, 32, 40, 48, 64, 256})) { fprintf(stderr, "cannot write %s\n", argv[1]); return 1; }
    if (argc > 2) writePreview(argv[2]);
    return 0;
}
