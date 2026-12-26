#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "core/protocol.h"
#include "core/schannel_tls.h"
#include "core/transfer.h"

#include <memory>
#include <string>
#include <vector>

namespace mtqt::ui {

// Fluent transfer progress + 6-digit SAS verification code window for sending files/folders
SendResult run_send_files_dialog(HWND owner,
                                 std::shared_ptr<TransferIdentity> identity,
                                 const std::string& device_name,
                                 const std::vector<PeerEndpoint>& endpoints,
                                 const std::vector<std::wstring>& paths);

// Fluent transfer progress + 6-digit SAS verification code window for sending text (MTT2)
SendResult run_send_text_dialog(HWND owner,
                                std::shared_ptr<TransferIdentity> identity,
                                const std::string& device_name,
                                const std::vector<PeerEndpoint>& endpoints,
                                const std::string& utf8_text,
                                const std::string& syntax = "Text");

// Modal incoming transfer confirmation dialog with prominent 6-digit SAS code
bool show_incoming_offer_dialog(HWND owner, const TransferOffer& offer);

// Show PC's own MT Quick Transfer QR code (for receiving from MT Manager / Python)
void show_receive_qr_dialog(HWND owner,
                            const std::string& qr_payload,
                            const std::string& device_name,
                            uint16_t port,
                            const std::string& fingerprint,
                            const std::wstring& save_dir);

} // namespace mtqt::ui
