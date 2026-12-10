#pragma once
#include <cstdint>
#include <vector>
#include <stdexcept>
#include <cstring>

// Decode a block-aligned sub-rectangle of DXT1, DXT3 or DXT5 directly into a caller-supplied
// RGBA8 destination buffer (`dst`, stride `dstPitch`), avoiding temporary allocations and copies.
// `rectX` and `rectY` must be multiples of 4.
inline void decodeDXTRegionInto(
    unsigned mode, uint32_t fullWidth, uint32_t fullHeight,
    const uint8_t* source, size_t sourceBytes,
    uint32_t rectX, uint32_t rectY, uint32_t rectW, uint32_t rectH,
    uint8_t* dst, uint32_t dstPitch) {
    if (mode != 1 && mode != 3 && mode != 5)
        throw std::invalid_argument("Unsupported DXT mode");
    if (!fullWidth || !fullHeight || !rectW || !rectH
        || rectX > fullWidth || rectY > fullHeight
        || rectW > fullWidth - rectX || rectH > fullHeight - rectY
        || (rectX & 3u) != 0 || (rectY & 3u) != 0)
        throw std::invalid_argument("Invalid DXT decode region");
    uint64_t blocksWide = (uint64_t(fullWidth) + 3) / 4;
    uint64_t blocksHigh = (uint64_t(fullHeight) + 3) / 4;
    uint32_t blockBytes = mode == 1 ? 8 : 16;
    if (blocksWide * blocksHigh * blockBytes > sourceBytes
        || uint64_t(fullWidth) * fullHeight > 0x1fffffff
        || !dst || dstPitch < rectW * 4u)
        throw std::invalid_argument("Invalid DXT dimensions or truncated blocks");

    const uint32_t bx0 = rectX / 4u, bx1 = (rectX + rectW + 3u) / 4u;
    const uint32_t by0 = rectY / 4u, by1 = (rectY + rectH + 3u) / 4u;
    const uint32_t rectEndX = rectX + rectW;
    const uint32_t rectEndY = rectY + rectH;

    for (uint32_t by = by0; by < by1; ++by) {
        const uint32_t py0 = by * 4u;
        const bool fullRows = (py0 + 4u <= rectEndY);
        const uint32_t rowCount = fullRows ? 4u : (rectEndY - py0);
        uint8_t* rowDstBase = dst + size_t(py0 - rectY) * dstPitch;

        for (uint32_t bx = bx0; bx < bx1; ++bx) {
            const uint8_t* block = source + (size_t(by) * blocksWide + bx) * blockBytes;
            const uint8_t* colors = block + (mode == 1 ? 0 : 8);
            uint16_t endpoints[2];
            std::memcpy(endpoints, colors, 4);
            uint8_t palette[4][4]{};
            for (unsigned i = 0; i < 2; ++i) {
                uint32_t r = (endpoints[i] >> 11) & 31;
                uint32_t g = (endpoints[i] >> 5) & 63;
                uint32_t b = endpoints[i] & 31;
                palette[i][0] = static_cast<uint8_t>((r << 3) | (r >> 2));
                palette[i][1] = static_cast<uint8_t>((g << 2) | (g >> 4));
                palette[i][2] = static_cast<uint8_t>((b << 3) | (b >> 2));
                palette[i][3] = 255;
            }
            if (mode != 1 || endpoints[0] > endpoints[1]) {
                for (unsigned c = 0; c < 3; ++c) {
                    palette[2][c] = static_cast<uint8_t>((2 * palette[0][c] + palette[1][c]) / 3);
                    palette[3][c] = static_cast<uint8_t>((palette[0][c] + 2 * palette[1][c]) / 3);
                }
                palette[2][3] = palette[3][3] = 255;
            } else {
                for (unsigned c = 0; c < 3; ++c)
                    palette[2][c] = static_cast<uint8_t>((palette[0][c] + palette[1][c]) / 2);
                palette[2][3] = 255;
            }

            uint32_t indices;
            std::memcpy(&indices, colors + 4, 4);
            uint8_t alpha[8]{};
            uint64_t alphaIndices = 0;
            if (mode == 5) {
                alpha[0] = block[0];
                alpha[1] = block[1];
                if (alpha[0] > alpha[1]) {
                    for (unsigned i = 1; i <= 6; ++i)
                        alpha[i + 1] = static_cast<uint8_t>(((7 - i) * alpha[0] + i * alpha[1]) / 7);
                } else {
                    for (unsigned i = 1; i <= 4; ++i)
                        alpha[i + 1] = static_cast<uint8_t>(((5 - i) * alpha[0] + i * alpha[1]) / 5);
                    alpha[6] = 0;
                    alpha[7] = 255;
                }
                for (unsigned i = 0; i < 6; ++i)
                    alphaIndices |= uint64_t(block[2 + i]) << (8 * i);
            }

            const uint32_t px0 = bx * 4u;
            const bool fullCols = (px0 + 4u <= rectEndX);
            uint8_t* blockDst = rowDstBase + size_t(px0 - rectX) * 4u;

            if (fullRows && fullCols) {
                for (unsigned ry = 0; ry < 4u; ++ry) {
                    uint8_t* outRow = blockDst + size_t(ry) * dstPitch;
                    for (unsigned rx = 0; rx < 4u; ++rx) {
                        const unsigned p = ry * 4u + rx;
                        const uint8_t* col = palette[(indices >> (p * 2u)) & 3u];
                        uint8_t px[4] = { col[0], col[1], col[2], col[3] };
                        if (mode == 3)
                            px[3] = static_cast<uint8_t>(((block[p / 2u] >> ((p & 1u) * 4u)) & 15u) * 17u);
                        else if (mode == 5)
                            px[3] = alpha[(alphaIndices >> (p * 3u)) & 7u];
                        std::memcpy(outRow + rx * 4u, px, 4);
                    }
                }
            } else {
                const uint32_t colCount = fullCols ? 4u : (rectEndX - px0);
                for (uint32_t ry = 0; ry < rowCount; ++ry) {
                    uint8_t* outRow = blockDst + size_t(ry) * dstPitch;
                    for (uint32_t rx = 0; rx < colCount; ++rx) {
                        const unsigned p = ry * 4u + rx;
                        const uint8_t* col = palette[(indices >> (p * 2u)) & 3u];
                        uint8_t px[4] = { col[0], col[1], col[2], col[3] };
                        if (mode == 3)
                            px[3] = static_cast<uint8_t>(((block[p / 2u] >> ((p & 1u) * 4u)) & 15u) * 17u);
                        else if (mode == 5)
                            px[3] = alpha[(alphaIndices >> (p * 3u)) & 7u];
                        std::memcpy(outRow + rx * 4u, px, 4);
                    }
                }
            }
        }
    }
}

// Decode DXT1, DXT3 or DXT5 into byte-ordered RGBA8, including partial edge blocks.
inline std::vector<uint8_t> decodeDXT(unsigned mode, uint32_t width, uint32_t height,
                                     const uint8_t* source, size_t sourceBytes) {
    if (mode != 1 && mode != 3 && mode != 5)
        throw std::invalid_argument("Unsupported DXT mode");
    uint64_t blocksWide = (uint64_t(width) + 3) / 4, blocksHigh = (uint64_t(height) + 3) / 4;
    uint32_t blockBytes = mode == 1 ? 8 : 16;
    if (!width || !height || blocksWide * blocksHigh * blockBytes > sourceBytes || uint64_t(width) * height > 0x1fffffff)
        throw std::invalid_argument("Invalid DXT dimensions or truncated blocks");
    std::vector<uint8_t> rgba(size_t(width) * height * 4);
    decodeDXTRegionInto(mode, width, height, source, sourceBytes, 0, 0, width, height, rgba.data(), width * 4);
    return rgba;
}
