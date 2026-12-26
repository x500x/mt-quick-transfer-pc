#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "core/protocol.h"
#include "core/schannel_tls.h"

#include <memory>
#include <string>
#include <vector>

namespace mtqt::ui {

// 1. Drag-select region on desktop to scan QR code (Esc to cancel)
bool capture_qr_from_screen(HWND owner, std::string& out_qr_text, std::string* err = nullptr);

// 2. Live Webcam QR scanner via Windows Media Foundation
bool capture_qr_from_webcam(HWND owner, std::string& out_qr_text, std::string* err = nullptr);

// 3. Decode QR image or mtquick:1 text from Windows Clipboard
bool capture_qr_from_clipboard(HWND owner, std::string& out_qr_text, std::string* err = nullptr);

// 4. Open image file (PNG/JPG/BMP/WEBP) and decode QR code
bool capture_qr_from_image_file(HWND owner, std::string& out_qr_text, std::string* err = nullptr);

// 5. Dialog to paste mtquick:1 QR payload text
bool prompt_qr_text_dialog(HWND owner, std::string& out_qr_text);

// 6. Dialog to connect via 6-digit Pairing Code ("123 456") OR manual "IP:Port" (+ optional fingerprint)
bool prompt_pairing_or_ip_dialog(HWND owner,
                                 const std::shared_ptr<TransferIdentity>& identity,
                                 std::vector<PeerEndpoint> known_peers,
                                 std::vector<PeerEndpoint>& out_endpoints);

// 7. Dialog to enter / paste text to send (MTT2)
bool prompt_send_text_dialog(HWND owner, std::string& out_utf8_text, std::string& out_syntax);

} // namespace mtqt::ui
