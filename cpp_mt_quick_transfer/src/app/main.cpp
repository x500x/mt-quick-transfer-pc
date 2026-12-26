#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <commctrl.h>
#include <ole2.h>
#include <shellapi.h>

#include "app/main_window.h"
#include "app/theme.h"
#include "core/discovery.h"
#include "core/ipc.h"
#include "core/protocol.h"
#include "core/qr_codec.h"
#include "core/schannel_tls.h"
#include "core/transfer.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

void attach_console_for_cli() {
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD ftype = (hOut && hOut != INVALID_HANDLE_VALUE) ? GetFileType(hOut) : FILE_TYPE_UNKNOWN;
    if (ftype == FILE_TYPE_UNKNOWN) {
        if (AttachConsole(ATTACH_PARENT_PROCESS)) {
            FILE* f = nullptr;
            freopen_s(&f, "CONOUT$", "w", stdout);
            freopen_s(&f, "CONOUT$", "w", stderr);
        }
    }
    SetConsoleOutputCP(CP_UTF8);
}

int run_cli_mode(const std::vector<std::wstring>& args) {
    attach_console_for_cli();
    mtqt::ensure_winsock_init();
    const std::wstring& cmd = args[1];

    if (cmd == L"--register-shell") {
        std::wstring dir = mtqt::get_executable_dir();
        std::string err;
        if (mtqt::register_shell_extension(dir + L"\\MTQuickTransferShellExt.dll",
                                           dir + L"\\MTQuickTransfer.exe", &err)) {
            printf("OK: registered HKCU shell extension.\n");
            return 0;
        }
        fprintf(stderr, "ERROR: %s\n", err.c_str());
        return 1;
    }

    if (cmd == L"--unregister-shell") {
        mtqt::unregister_shell_extension();
        printf("OK: unregistered HKCU shell extension.\n");
        return 0;
    }

    if (cmd == L"--cli-scan") {
        int timeout_ms = 2000;
        std::vector<std::string> extras;
        for (size_t i = 2; i < args.size(); ++i) {
            if (args[i] == L"--timeout" && i + 1 < args.size()) {
                timeout_ms = _wtoi(args[++i].c_str());
            } else if (args[i] == L"--extra" && i + 1 < args.size()) {
                extras.push_back(mtqt::wide_to_utf8(args[++i]));
            }
        }
        std::string err;
        auto id = mtqt::TransferIdentity::generate_ephemeral(&err);
        if (!id) { fprintf(stderr, "ID err: %s\n", err.c_str()); return 2; }
        auto peers = mtqt::scan_lan_peers(id, timeout_ms, extras, true, false);
        printf("FOUND %zu\n", peers.size());
        for (const auto& p : peers) {
            printf("PEER\t%s\t%s\t%s\t%u\t%s\t%s\t%s\n",
                   p.name.c_str(), p.fingerprint.c_str(), p.host.c_str(), p.port,
                   p.device_type.c_str(), p.source.c_str(), p.pairing_code.c_str());
        }
        return 0;
    }

    if (cmd == L"--cli-send-files") {
        std::string host;
        uint16_t port = 0;
        std::string fp;
        std::string qr_text;
        std::string name = "CppSender";
        std::vector<std::wstring> paths;
        for (size_t i = 2; i < args.size(); ++i) {
            if (args[i] == L"--host" && i + 1 < args.size()) host = mtqt::wide_to_utf8(args[++i]);
            else if (args[i] == L"--port" && i + 1 < args.size()) port = static_cast<uint16_t>(_wtoi(args[++i].c_str()));
            else if (args[i] == L"--fp" && i + 1 < args.size()) fp = mtqt::wide_to_utf8(args[++i]);
            else if (args[i] == L"--qr" && i + 1 < args.size()) qr_text = mtqt::wide_to_utf8(args[++i]);
            else if (args[i] == L"--name" && i + 1 < args.size()) name = mtqt::wide_to_utf8(args[++i]);
            else paths.push_back(args[i]);
        }
        std::string err;
        auto id = mtqt::TransferIdentity::generate_ephemeral(&err);
        if (!id) { fprintf(stderr, "ID err: %s\n", err.c_str()); return 2; }

        std::vector<mtqt::PeerEndpoint> eps;
        if (!qr_text.empty()) {
            eps = mtqt::parse_qr_payload(qr_text, &err);
        } else if (!host.empty() && port > 0) {
            mtqt::PeerEndpoint ep;
            ep.host = host;
            ep.port = port;
            ep.fingerprint = fp;
            ep.name = host + ":" + std::to_string(port);
            eps.push_back(ep);
        }
        if (eps.empty() || paths.empty()) {
            fprintf(stderr, "Usage: --cli-send-files --host IP --port PORT [--fp HEX] <paths...>\n");
            return 1;
        }
        mtqt::QuickTransferSender sender(id, name, "unknown");
        auto res = sender.send_files(eps, paths, true);
        if (res.ok) {
            printf("SEND_FILES_OK entries=%d bytes=%lld sas=%s peer=%s\n",
                   res.entry_count, static_cast<long long>(res.total_bytes),
                   res.verification_code.c_str(), res.peer_name.c_str());
            return 0;
        }
        fprintf(stderr, "SEND_FILES_FAIL: %s\n", res.error.c_str());
        return 3;
    }

    if (cmd == L"--cli-send-text") {
        std::string host, fp, text, syntax = "Text", name = "CppSender";
        uint16_t port = 0;
        for (size_t i = 2; i < args.size(); ++i) {
            if (args[i] == L"--host" && i + 1 < args.size()) host = mtqt::wide_to_utf8(args[++i]);
            else if (args[i] == L"--port" && i + 1 < args.size()) port = static_cast<uint16_t>(_wtoi(args[++i].c_str()));
            else if (args[i] == L"--fp" && i + 1 < args.size()) fp = mtqt::wide_to_utf8(args[++i]);
            else if (args[i] == L"--text" && i + 1 < args.size()) text = mtqt::wide_to_utf8(args[++i]);
            else if (args[i] == L"--text-file" && i + 1 < args.size()) {
                HANDLE h = CreateFileW(args[++i].c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
                if (h != INVALID_HANDLE_VALUE) {
                    LARGE_INTEGER sz{};
                    GetFileSizeEx(h, &sz);
                    text.resize(static_cast<size_t>(sz.QuadPart));
                    DWORD got = 0;
                    ReadFile(h, text.data(), static_cast<DWORD>(text.size()), &got, nullptr);
                    text.resize(got);
                    CloseHandle(h);
                }
            }
            else if (args[i] == L"--syntax" && i + 1 < args.size()) syntax = mtqt::wide_to_utf8(args[++i]);
            else if (args[i] == L"--name" && i + 1 < args.size()) name = mtqt::wide_to_utf8(args[++i]);
        }
        std::string err;
        auto id = mtqt::TransferIdentity::generate_ephemeral(&err);
        if (!id) { fprintf(stderr, "ID err: %s\n", err.c_str()); return 2; }
        mtqt::PeerEndpoint ep;
        ep.host = host; ep.port = port; ep.fingerprint = fp; ep.name = host;
        mtqt::QuickTransferSender sender(id, name, "unknown");
        auto res = sender.send_text({ ep }, text, syntax);
        if (res.ok) {
            printf("SEND_TEXT_OK sas=%s peer=%s\n", res.verification_code.c_str(), res.peer_name.c_str());
            return 0;
        }
        fprintf(stderr, "SEND_TEXT_FAIL: %s\n", res.error.c_str());
        return 3;
    }

    if (cmd == L"--cli-recv") {
        std::wstring save_dir = L".\\cpp_recv_out";
        uint16_t port = 0;
        int max_transfers = 1;
        std::string name = "CppReceiver";
        mtqt::ConflictPolicy conflict = mtqt::ConflictPolicy::AutoRename;
        for (size_t i = 2; i < args.size(); ++i) {
            if (args[i] == L"--out" && i + 1 < args.size()) save_dir = args[++i];
            else if (args[i] == L"--port" && i + 1 < args.size()) port = static_cast<uint16_t>(_wtoi(args[++i].c_str()));
            else if (args[i] == L"--count" && i + 1 < args.size()) max_transfers = _wtoi(args[++i].c_str());
            else if (args[i] == L"--name" && i + 1 < args.size()) name = mtqt::wide_to_utf8(args[++i]);
            else if (args[i] == L"--conflict" && i + 1 < args.size()) {
                std::wstring v = args[++i];
                if (v == L"overwrite") conflict = mtqt::ConflictPolicy::Overwrite;
                else if (v == L"skip") conflict = mtqt::ConflictPolicy::Skip;
                else conflict = mtqt::ConflictPolicy::AutoRename;
            }
        }
        std::string err;
        auto id = mtqt::TransferIdentity::generate_ephemeral(&err);
        if (!id) { fprintf(stderr, "ID err: %s\n", err.c_str()); return 2; }
        mtqt::QuickTransferReceiver rx(id, save_dir, name, "unknown", port, true, false);
        rx.set_conflict_policy(conflict);
        std::atomic<int> done_count{ 0 };
        std::atomic<int> ok_count{ 0 };
        rx.set_on_offer([](const mtqt::TransferOffer& o) {
            printf("OFFER id=%s is_text=%d title=%s entries=%d bytes=%lld sas=%s\n",
                   o.transfer_id.c_str(), o.is_text ? 1 : 0, o.title.c_str(),
                   o.entry_count, static_cast<long long>(o.total_bytes), o.verification_code.c_str());
            fflush(stdout);
            return true;
        });
        rx.set_on_complete([&](const mtqt::ReceiveResult& r) {
            if (r.ok) {
                ++ok_count;
                if (r.offer.is_text) {
                    printf("RECV_TEXT_OK len=%zu\n", r.received_text.size());
                } else {
                    printf("RECV_FILES_OK entries=%d bytes=%lld skipped=%d\n",
                           r.offer.entry_count, static_cast<long long>(r.bytes_transferred), r.skipped_count);
                }
            } else {
                fprintf(stderr, "RECV_FAIL: %s\n", r.error.c_str());
            }
            fflush(stdout);
            ++done_count;
        });
        uint16_t bound = rx.start(&err);
        if (bound == 0) { fprintf(stderr, "RX start fail: %s\n", err.c_str()); return 2; }
        printf("READY port=%u udp=%u fp=%s\n", bound, rx.udp_port(), id->fingerprint().c_str());
        fflush(stdout);

        int waited_ms = 0;
        while (done_count.load() < max_transfers && waited_ms < 60000) {
            Sleep(50);
            waited_ms += 50;
        }
        rx.stop();
        return ok_count.load() == max_transfers ? 0 : 4;
    }

    if (cmd == L"--cli-test-qr") {
        // Test either decoding an image file or encode->decode roundtrip
        if (args.size() >= 3 && args[2] == L"--decode" && args.size() >= 4) {
            std::string err;
            auto r = mtqt::decode_qr_from_file(args[3], &err);
            if (r.ok) {
                printf("QR_DECODE_OK v=%d ec=%c text=%s\n", r.version, r.ec_level, r.text.c_str());
                return 0;
            }
            fprintf(stderr, "QR_DECODE_FAIL: %s\n", err.c_str());
            return 5;
        }
        // Encode -> render to grayscale -> decode self-test
        std::string payload = mtqt::encode_qr_payload(
            "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
            45678, { "192.168.1.105", "10.0.0.5" }, "MT手机测试设备");
        auto mat = mtqt::encode_qr_matrix(payload, 1);
        if (mat.size <= 0) { fprintf(stderr, "QR_ENCODE_FAIL\n"); return 5; }
        int scale = 6, quiet = 4;
        int dim = (mat.size + quiet * 2) * scale;
        std::vector<uint8_t> gray(static_cast<size_t>(dim) * dim, 255);
        for (int y = 0; y < mat.size; ++y) {
            for (int x = 0; x < mat.size; ++x) {
                if (mat.at(x, y)) {
                    for (int dy = 0; dy < scale; ++dy)
                        for (int dx = 0; dx < scale; ++dx)
                            gray[static_cast<size_t>((y + quiet) * scale + dy) * dim + (x + quiet) * scale + dx] = 0;
                }
            }
        }
        auto dec = mtqt::decode_qr_from_gray(gray.data(), dim, dim, dim);
        if (!dec.ok || dec.text != payload) {
            fprintf(stderr, "QR_ROUNDTRIP_FAIL ok=%d\n", dec.ok ? 1 : 0);
            return 5;
        }
        printf("QR_ROUNDTRIP_OK size=%d v=%d ec=%c\n", mat.size, dec.version, dec.ec_level);
        return 0;
    }

    return -1;
}

} // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    std::vector<std::wstring> args;
    for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
    if (argv) LocalFree(argv);

    // Handle headless CLI & test commands before GUI init
    if (args.size() >= 2 &&
        (args[1].rfind(L"--cli-", 0) == 0 ||
         args[1] == L"--register-shell" ||
         args[1] == L"--unregister-shell")) {
        int rc = run_cli_mode(args);
        if (rc >= 0) return rc;
    }

    // Parse GUI startup flags
    bool start_hidden = false;
    bool open_drop_win = false;
    std::wstring send_list_file;
    std::string target_spec;
    std::string send_mode = "dialog";
    int flyout_x = -1;
    int flyout_y = -1;
    std::vector<std::wstring> direct_paths;

    for (size_t i = 1; i < args.size(); ++i) {
        if (args[i] == L"--tray") {
            start_hidden = true;
        } else if (args[i] == L"--drop-window") {
            open_drop_win = true;
        } else if (args[i] == L"--send-list" && i + 1 < args.size()) {
            send_list_file = args[++i];
        } else if (args[i] == L"--target" && i + 1 < args.size()) {
            target_spec = mtqt::wide_to_utf8(args[++i]);
        } else if (args[i] == L"--mode" && i + 1 < args.size()) {
            send_mode = mtqt::wide_to_utf8(args[++i]);
        } else if (args[i] == L"--flyout-x" && i + 1 < args.size()) {
            flyout_x = _wtoi(args[++i].c_str());
        } else if (args[i] == L"--flyout-y" && i + 1 < args.size()) {
            flyout_y = _wtoi(args[++i].c_str());
        } else if (args[i] == L"--send") {
            for (size_t j = i + 1; j < args.size(); ++j) direct_paths.push_back(args[j]);
            break;
        } else if (!args[i].empty() && args[i][0] != L'-') {
            direct_paths.push_back(args[i]);
        }
    }

    if (!direct_paths.empty() && send_list_file.empty()) {
        send_list_file = mtqt::write_temp_path_list(direct_paths);
    }

    // Single-instance check: forward request to running instance over Named Pipe if alive!
    if (!send_list_file.empty()) {
        if (send_mode == "flyout") {
            if (mtqt::ipc_quick_flyout(flyout_x, flyout_y, send_list_file, 400)) {
                return 0;
            }
        } else if (mtqt::ipc_send_files(target_spec, send_mode, send_list_file, 400)) {
            return 0;
        }
    } else if (open_drop_win) {
        if (mtqt::ipc_send_command("SHOW_DROP", 200)) return 0;
    } else if (!start_hidden) {
        if (mtqt::ipc_send_command("SHOW_MAIN", 200)) return 0;
    }

    OleInitialize(nullptr);
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_STANDARD_CLASSES | ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icc);
    mtqt::ensure_winsock_init();

    std::string err;
    auto identity = mtqt::TransferIdentity::load_or_create(mtqt::TransferIdentity::default_identity_path(), &err);
    if (!identity) {
        MessageBoxW(nullptr, mtqt::utf8_to_wide("初始化 mTLS 身份证书失败:\n" + err).c_str(),
                    L"MT 文件快传", MB_ICONERROR);
        OleUninitialize();
        return 1;
    }

    mtqt::ui::MainWindow win(identity, mtqt::get_default_device_name());
    bool hide_main = start_hidden || (!send_list_file.empty() && (send_mode == "direct" || send_mode == "flyout"));
    if (!win.create(hide_main, open_drop_win)) {
        OleUninitialize();
        return 1;
    }

    if (!send_list_file.empty()) {
        mtqt::IpcSendRequest req;
        req.target_spec = target_spec;
        req.mode = send_mode;
        req.cursor_x = flyout_x;
        req.cursor_y = flyout_y;
        req.paths = mtqt::read_path_list_file(send_list_file, true);
        if (!req.paths.empty()) {
            win.handle_external_send_request(req);
        }
    }

    int rc = win.run_message_loop();
    OleUninitialize();
    return rc;
}
