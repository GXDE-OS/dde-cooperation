// SPDX-FileCopyrightText: 2026 GXDE OS
// SPDX-License-Identifier: GPL-3.0-or-later

#include "platform/WaylandClipboardImage.h"
#include "base/Log.h"

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_PSD
#define STBI_NO_TGA
#define STBI_NO_GIF
#define STBI_NO_HDR
#define STBI_NO_PIC
#define STBI_NO_PNM
#define STBI_NO_LINEAR
#include "stb_image.h"

#include <climits>
#include <cstdint>
#include <memory>
#include <vector>

namespace {

constexpr std::size_t kMaxImageBytes = 50 * 1024 * 1024;

void appendLE16(std::string& out, std::uint16_t value)
{
    out.push_back(static_cast<char>(value & 0xffu));
    out.push_back(static_cast<char>((value >> 8) & 0xffu));
}

void appendLE32(std::string& out, std::uint32_t value)
{
    out.push_back(static_cast<char>(value & 0xffu));
    out.push_back(static_cast<char>((value >> 8) & 0xffu));
    out.push_back(static_cast<char>((value >> 16) & 0xffu));
    out.push_back(static_cast<char>((value >> 24) & 0xffu));
}

void writeLE16(std::uint8_t*& dst, std::uint16_t value)
{
    dst[0] = static_cast<std::uint8_t>(value & 0xffu);
    dst[1] = static_cast<std::uint8_t>((value >> 8) & 0xffu);
    dst += 2;
}

void writeLE32(std::uint8_t*& dst, std::uint32_t value)
{
    dst[0] = static_cast<std::uint8_t>(value & 0xffu);
    dst[1] = static_cast<std::uint8_t>((value >> 8) & 0xffu);
    dst[2] = static_cast<std::uint8_t>((value >> 16) & 0xffu);
    dst[3] = static_cast<std::uint8_t>((value >> 24) & 0xffu);
    dst += 4;
}

} // namespace

std::string waylandClipboardImageToBmpDib(const std::string& imageData)
{
    if (imageData.empty() || imageData.size() > kMaxImageBytes
        || imageData.size() > static_cast<std::size_t>(INT_MAX)) {
        return {};
    }

    int width = 0;
    int height = 0;
    int channels = 0;
    using Pixels = std::unique_ptr<unsigned char, decltype(&stbi_image_free)>;
    Pixels pixels(stbi_load_from_memory(
                          reinterpret_cast<const stbi_uc*>(imageData.data()),
                          static_cast<int>(imageData.size()), &width, &height, &channels, 4),
                  &stbi_image_free);
    if (!pixels) {
        LOG((CLOG_WARN "Wayland backend: cannot decode clipboard image: %s",
             stbi_failure_reason()));
        return {};
    }

    constexpr int kMaxImageDimension = 16384;
    if (width <= 0 || height <= 0 || width > kMaxImageDimension
        || height > kMaxImageDimension) {
        LOG((CLOG_WARN "Wayland backend: clipboard image has invalid size %dx%d", width, height));
        return {};
    }
    if (width > (INT_MAX - 3) / 3)
        return {};

    const int rowSize = ((width * 3 + 3) / 4) * 4;
    const int imageSize = rowSize * height;
    if (imageSize > INT_MAX - 40 || imageSize / height != rowSize)
        return {};

    std::vector<std::uint8_t> result(40 + static_cast<std::size_t>(imageSize));
    std::uint8_t* dst = result.data();

    writeLE32(dst, 40);
    writeLE32(dst, static_cast<std::uint32_t>(width));
    writeLE32(dst, static_cast<std::uint32_t>(height));
    writeLE16(dst, 1);
    writeLE16(dst, 24);
    writeLE32(dst, 0);
    writeLE32(dst, static_cast<std::uint32_t>(imageSize));
    writeLE32(dst, 0);
    writeLE32(dst, 0);
    writeLE32(dst, 0);
    writeLE32(dst, 0);

    const int srcStride = width * 4;
    const unsigned char* srcRow = pixels.get() + (height - 1) * srcStride;
    std::uint8_t* dstRow = dst;
    for (int y = 0; y < height; ++y) {
        const unsigned char* src = srcRow;
        std::uint8_t* dstPixel = dstRow;
        for (int x = 0; x < width; ++x) {
            dstPixel[0] = src[2];
            dstPixel[1] = src[1];
            dstPixel[2] = src[0];
            src += 4;
            dstPixel += 3;
        }
        srcRow -= srcStride;
        dstRow += rowSize;
    }

    return std::string(reinterpret_cast<const char*>(result.data()), result.size());
}

std::string waylandClipboardBmpDibToBmpFile(const std::string& dibData)
{
    if (dibData.size() <= 40)
        return {};

    std::string result;
    result.reserve(14 + dibData.size());
    result.push_back('B');
    result.push_back('M');
    appendLE32(result, static_cast<std::uint32_t>(14 + dibData.size()));
    appendLE16(result, 0);
    appendLE16(result, 0);
    appendLE32(result, 14 + 40);
    result.append(dibData);
    return result;
}
