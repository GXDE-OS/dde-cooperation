// SPDX-FileCopyrightText: 2026 GXDE OS
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <string>

// Convert a PNG/JPEG/BMP image to the BMP DIB format used by Barrier's
// kBitmap clipboard format. Returns an empty string on failure.
std::string waylandClipboardImageToBmpDib(const std::string& imageData);

// Prefix a Barrier BMP DIB (BITMAPINFOHEADER + pixels) with a BMP file
// header so it can be advertised as image/bmp on Wayland.
std::string waylandClipboardBmpDibToBmpFile(const std::string& dibData);
