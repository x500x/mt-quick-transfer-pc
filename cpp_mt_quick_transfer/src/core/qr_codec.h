#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mtqt {

struct QrMatrix {
    int                  size = 0; // modules per side (21..177)
    std::vector<uint8_t> modules;  // size*size, 1 = dark, 0 = light

    uint8_t at(int x, int y) const {
        if (x < 0 || y < 0 || x >= size || y >= size) return 0;
        return modules[static_cast<size_t>(y) * size + x];
    }
};

struct QrDecodeResult {
    bool        ok = false;
    std::string text;
    int         version = 0;
    char        ec_level = '?';
    float       corners[4][2]{}; // TL, TR, BR, BL in image pixel coordinates
};

// Encode UTF-8 string into an ISO/IEC 18004 QR code matrix (Byte mode, ECC Level M by default).
// ec_level: 0=L, 1=M, 2=Q, 3=H. Returns empty matrix (size==0) on failure.
QrMatrix encode_qr_matrix(const std::string& utf8_text, int ec_level = 1);

// Decode QR code from an 8-bit grayscale image buffer (row-major, stride >= width).
QrDecodeResult decode_qr_from_gray(const uint8_t* gray, int width, int height, int stride = 0);

// Decode QR code from a 32-bit BGRA / BGRX buffer (standard Windows DIB / WIC / MediaFoundation RGB32).
QrDecodeResult decode_qr_from_bgra(const uint8_t* bgra, int width, int height, int stride = 0);

// Decode QR code from an image file (PNG, JPG, BMP, GIF, WEBP, TIFF) via Windows Imaging Component (WIC).
QrDecodeResult decode_qr_from_file(const std::wstring& file_path, std::string* err = nullptr);

// Decode QR code from an HBITMAP (e.g. clipboard or screen snip).
QrDecodeResult decode_qr_from_hbitmap(void* hbitmap_ptr);

} // namespace mtqt
