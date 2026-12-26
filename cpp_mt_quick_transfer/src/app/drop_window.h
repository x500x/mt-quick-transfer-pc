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

class FloatingDropWindow {
public:
    using DropCallback       = std::function<void(const std::vector<std::wstring>& paths, HWND drop_hwnd)>;
    using PickTargetCallback = std::function<void(HWND drop_hwnd, POINT screen_pt)>;
    using OpenMainCallback   = std::function<void()>;

    FloatingDropWindow() = default;
    ~FloatingDropWindow();

    bool create(HWND owner = nullptr);
    void destroy();
    void show(bool visible);
    bool is_visible() const;
    HWND hwnd() const { return hwnd_; }

    void set_target_label(const std::string& label, bool has_pinned_target);
    void set_online_count(size_t count);
    void set_on_drop(DropCallback cb) { on_drop_ = std::move(cb); }
    void set_on_pick_target(PickTargetCallback cb) { on_pick_target_ = std::move(cb); }
    void set_on_open_main(OpenMainCallback cb) { on_open_main_ = std::move(cb); }

    void refresh_theme();

private:
    class DropTargetImpl;
    friend class DropTargetImpl;

    static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT handle_msg(UINT msg, WPARAM wp, LPARAM lp);
    void    paint();
    void    set_drag_over(bool active);
    void    handle_dropped_paths(std::vector<std::wstring> paths);

    HWND               hwnd_ = nullptr;
    HICON              mt_icon_ = nullptr;
    DropTargetImpl*    drop_target_ = nullptr;
    bool               drag_active_ = false;
    bool               pinned_target_ = false;
    bool               hover_close_ = false;
    bool               hover_target_ = false;
    bool               hover_main_ = false;
    std::string        target_label_ = "拖放时自动选择接收端";
    size_t             online_count_ = 0;

    DropCallback       on_drop_;
    PickTargetCallback on_pick_target_;
    OpenMainCallback   on_open_main_;
};

} // namespace mtqt::ui
