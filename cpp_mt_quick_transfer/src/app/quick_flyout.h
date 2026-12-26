#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include "core/protocol.h"

#include <functional>
#include <string>
#include <vector>

namespace mtqt::ui {

// Windows 11 native-style cursor-anchored live quick-send flyout
// Dynamically owned by MTQuickTransfer.exe so Explorer right-click shows live streaming peers!
class QuickFlyoutWindow {
public:
    using SendPeerCallback   = std::function<void(const PeerEndpoint&, const std::vector<std::wstring>&)>;
    using ActionCallback     = std::function<void(const std::vector<std::wstring>&)>;
    using VoidCallback       = std::function<void()>;
    using VisibilityCallback = std::function<void(bool)>;

    QuickFlyoutWindow() = default;
    ~QuickFlyoutWindow();

    void set_on_send_peer(SendPeerCallback cb) { on_send_peer_ = std::move(cb); }
    void set_on_qr(ActionCallback cb) { on_qr_ = std::move(cb); }
    void set_on_pair(ActionCallback cb) { on_pair_ = std::move(cb); }
    void set_on_open_main(ActionCallback cb) { on_open_main_ = std::move(cb); }
    void set_on_rescan(VoidCallback cb) { on_rescan_ = std::move(cb); }
    void set_on_visibility_changed(VisibilityCallback cb) { on_visibility_changed_ = std::move(cb); }

    void show_at(int screen_x, int screen_y,
                 const std::vector<std::wstring>& paths,
                 const std::vector<PeerEndpoint>& initial_peers);
    void update_peers(const std::vector<PeerEndpoint>& peers);
    void hide();
    bool is_visible() const;

private:
    struct HitItem {
        int  id = 0; // >= 1000: peer index (id - 1000); 1=rescan, 2=close, 3=qr, 4=pair, 5=main
        RECT rect{};
    };

    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handle_msg(UINT msg, WPARAM wp, LPARAM lp);
    void    reposition_and_resize();
    void    paint();
    void    trigger_item(int id);

    HWND                      hwnd_ = nullptr;
    HICON                     mt_icon_ = nullptr;
    int                       anchor_x_ = 0;
    int                       anchor_y_ = 0;
    std::vector<std::wstring> paths_;
    std::vector<PeerEndpoint> peers_;
    std::vector<HitItem>      hits_;
    int                       hover_id_ = -1;
    int                       kbd_peer_idx_ = -1;
    int                       anim_tick_ = 0;
    bool                      scanning_hint_ = true;

    SendPeerCallback          on_send_peer_;
    ActionCallback            on_qr_;
    ActionCallback            on_pair_;
    ActionCallback            on_open_main_;
    VoidCallback              on_rescan_;
    VisibilityCallback        on_visibility_changed_;
};

} // namespace mtqt::ui
