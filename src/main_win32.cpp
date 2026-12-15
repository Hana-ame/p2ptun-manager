// p2ptun-manager — 极简卡片式 Win32 GUI（C++17，零依赖）
//
// 设计目标：一条隧道 = 一张卡片 = 本地端口 + ID + 三个按钮。
// 没有列表选中态、没有 Tab、没有预设下拉、没有高级参数面板。
// 全局只有一处 Secret。
// p2ptun.exe 本体永不修改，仅以子进程方式拉起。

#include "core.hpp"
#include "process_manager.hpp"

#ifdef _WIN32
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "winhttp.lib")

namespace {

// ---------------------------------------------------------------------------
// 控件 ID
// ---------------------------------------------------------------------------
constexpr int IDC_BTN_ADD       = 1003;
constexpr int IDC_BTN_LOG       = 1004;
constexpr int IDC_EDT_LOG       = 1005;
constexpr int IDC_BTN_CLEAR_LOG = 1006;
constexpr int IDC_BTN_DOWNLOAD  = 1007;
constexpr int IDC_BTN_RELEASES  = 1008;

constexpr int CARD_BASE   = 3000;
constexpr int CARD_STRIDE = 8;

enum CardSlot : int {
    CS_ID = 0,
    CS_PORT,
    CS_SECRET,
    CS_RAND,
    CS_SERVER,
    CS_CLIENT,
    CS_STOP,
    CS_DEL
};

constexpr UINT WM_APP_REFRESH = WM_APP + 11;
constexpr UINT WM_APP_DOWNLOAD_PROGRESS = WM_APP + 12;
constexpr UINT WM_APP_DOWNLOAD_DONE     = WM_APP + 13;

// ---------------------------------------------------------------------------
// 配色（浅色扁平）
// ---------------------------------------------------------------------------
const COLORREF CLR_BG        = RGB(0xF4, 0xF5, 0xF7);
const COLORREF CLR_CARD      = RGB(0xFF, 0xFF, 0xFF);
const COLORREF CLR_CARD_LINE = RGB(0xE3, 0xE6, 0xEA);
const COLORREF CLR_FIELD     = RGB(0xF1, 0xF3, 0xF5);
const COLORREF CLR_TEXT      = RGB(0x11, 0x18, 0x27);
const COLORREF CLR_TEXT_DIM  = RGB(0x6B, 0x72, 0x80);
const COLORREF CLR_TEXT_FAINT= RGB(0x9C, 0xA3, 0xAF);
const COLORREF CLR_PRIMARY   = RGB(0x25, 0x63, 0xEB);
const COLORREF CLR_PRIMARY_D = RGB(0x1D, 0x4E, 0xD8);
const COLORREF CLR_GREEN     = RGB(0x16, 0xA3, 0x4A);
const COLORREF CLR_GREEN_D   = RGB(0x11, 0x8B, 0x3E);
const COLORREF CLR_RED       = RGB(0xDC, 0x26, 0x26);
const COLORREF CLR_RED_D     = RGB(0xB9, 0x1C, 0x1C);
const COLORREF CLR_GRAY_BTN  = RGB(0xF3, 0xF4, 0xF6);
const COLORREF CLR_GRAY_LINE = RGB(0xD5, 0xD9, 0xDE);

// ---------------------------------------------------------------------------
// 布局常量（96-DPI 基准）
// ---------------------------------------------------------------------------
constexpr int L_PADX      = 16;
constexpr int L_HDR_H     = 56;
constexpr int L_CARD_H    = 170;
constexpr int L_CARD_GAP  = 10;
constexpr int L_CARD_INNER = 16;
constexpr int L_LOG_H     = 132;
constexpr int L_SCROLL_W  = 16;

// ---------------------------------------------------------------------------
// 全局状态
// ---------------------------------------------------------------------------
int g_dpi = 96;

HWND g_hwnd        = nullptr;
HWND g_card_view   = nullptr;   // 卡片视口子窗口：固定大小的裁剪窗口
HWND g_card_canvas = nullptr;   // 卡片画布子窗口：承载所有卡片与控件，滚动时仅整体平移此窗口
HWND g_btn_add     = nullptr;
HWND g_btn_log     = nullptr;
HWND g_edt_log     = nullptr;
HWND g_btn_clear   = nullptr;
HWND g_btn_download = nullptr;
HWND g_btn_releases = nullptr;

HFONT g_font       = nullptr;
HFONT g_font_bold  = nullptr;
HFONT g_font_small = nullptr;

HBRUSH g_brush_bg      = nullptr;
HBRUSH g_brush_card    = nullptr;
HBRUSH g_brush_field   = nullptr;
HBRUSH g_brush_white   = nullptr;

p2ptun::MultiTunnelManager* g_mgr = nullptr;

struct Card {
    std::string id;                 // 绑定的配置 id
    std::string mode = "expose";
    bool running = false;
    bool failed  = false;
    std::string status;
    std::string traffic;
    HWND h_id     = nullptr;
    HWND h_port   = nullptr;
    HWND h_secret = nullptr;
    HWND h_rand   = nullptr;
    HWND h_server = nullptr;
    HWND h_client = nullptr;
    HWND h_stop   = nullptr;
    HWND h_del    = nullptr;
    RECT rc{};                      // 画布客户区坐标（固定，不含滚动偏移）
};

std::vector<Card> g_cards;
int  g_scroll     = 0;
bool g_show_log   = false;
int  g_card_area_h = 0;
int  g_card_top    = 0;
int  g_card_bottom = 0;
int  g_card_view_w = 0;
int  g_client_w    = 0;
int  g_client_h    = 0;
std::atomic<bool> g_stopping{false};
std::atomic<bool> g_downloading{false};
std::atomic<int>  g_download_percent{-1};
std::thread g_poll_thread;

// ---------------------------------------------------------------------------
// 基础工具
// ---------------------------------------------------------------------------
int Scale(int v) { return MulDiv(v, g_dpi, 96); }

std::wstring ToW(const std::string& utf8) {
    if (utf8.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), &w[0], n);
    return w;
}

std::string ToU8(const std::wstring& w) {
    if (w.empty()) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return "";
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

std::string GetCtrlTextU8(HWND hCtrl) {
    if (!hCtrl) return "";
    int len = GetWindowTextLengthW(hCtrl);
    if (len <= 0) return "";
    std::wstring buf(static_cast<size_t>(len + 1), L'\0');
    GetWindowTextW(hCtrl, &buf[0], len + 1);
    buf.resize(static_cast<size_t>(len));
    return p2ptun::Trim(ToU8(buf));
}

void SetCtrlTextU8(HWND hCtrl, const std::string& text) {
    if (!hCtrl) return;
    std::wstring w = ToW(text);
    SetWindowTextW(hCtrl, w.c_str());
}

void UpdateDpiFromWindow(HWND hwnd) {
    UINT dpi = 96;
    if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
        using GetDpiForWindow_t = UINT (WINAPI*)(HWND);
        if (auto fn = reinterpret_cast<GetDpiForWindow_t>(reinterpret_cast<void*>(GetProcAddress(user32, "GetDpiForWindow")))) {
            dpi = fn(hwnd);
        }
    }
    g_dpi = dpi > 0 ? dpi : 96;
}

// 去掉 UTF-8 里的 emoji / 符号，只留文字（GDI 画不出彩色 emoji）
std::string StripEmoji(const std::string& s) {
    std::string out;
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = static_cast<unsigned char>(s[i]);
        if ((c & 0xF8) == 0xF0) {           // 4 字节（emoji 主体）
            i += 4;
            continue;
        }
        if ((c & 0xF0) == 0xE0 && i + 2 < s.size()) {   // 3 字节
            unsigned cp = (static_cast<unsigned>(c & 0x0F) << 12) |
                          (static_cast<unsigned>(s[i + 1] & 0x3F) << 6) |
                          static_cast<unsigned>(s[i + 2] & 0x3F);
            if (cp >= 0x2000 && cp <= 0x2BFF) {         // 各类符号/箭头/几何形状
                i += 3;
                continue;
            }
            out.push_back(s[i]); out.push_back(s[i + 1]); out.push_back(s[i + 2]);
            i += 3;
            continue;
        }
        out.push_back(s[i]);
        ++i;
    }
    return p2ptun::Trim(out);
}

std::string DefaultConfigFileNextToExe() {
    wchar_t path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return "config.json";
    std::wstring p(path, n);
    size_t slash = p.find_last_of(L"\\/");
    if (slash != std::wstring::npos) p = p.substr(0, slash + 1);
    p += L"config.json";
    return ToU8(p);
}

// ---------------------------------------------------------------------------
// 字体 / 画刷
// ---------------------------------------------------------------------------
void CreateUiResources() {
    g_font = CreateFontW(-Scale(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                         DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                         CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
    g_font_bold = CreateFontW(-Scale(14), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");
    g_font_small = CreateFontW(-Scale(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Microsoft YaHei UI");

    g_brush_bg    = CreateSolidBrush(CLR_BG);
    g_brush_card  = CreateSolidBrush(CLR_CARD);
    g_brush_field = CreateSolidBrush(CLR_FIELD);
    g_brush_white = CreateSolidBrush(CLR_CARD);
}

void DestroyUiResources() {
    if (g_font)       { DeleteObject(g_font);       g_font = nullptr; }
    if (g_font_bold)  { DeleteObject(g_font_bold);  g_font_bold = nullptr; }
    if (g_font_small) { DeleteObject(g_font_small); g_font_small = nullptr; }
    if (g_brush_bg)    { DeleteObject(g_brush_bg);    g_brush_bg = nullptr; }
    if (g_brush_card)  { DeleteObject(g_brush_card);  g_brush_card = nullptr; }
    if (g_brush_field) { DeleteObject(g_brush_field); g_brush_field = nullptr; }
    if (g_brush_white) { DeleteObject(g_brush_white); g_brush_white = nullptr; }
}

// ---------------------------------------------------------------------------
// 控件工厂
// ---------------------------------------------------------------------------
HWND MakeEdit(HWND parent, int id, const std::string& text, DWORD extra_style = 0) {
    HWND h = CreateWindowExW(
        0, L"EDIT", ToW(text).c_str(),
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | ES_LEFT | ES_AUTOHSCROLL | extra_style,
        0, 0, 10, 10, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        GetModuleHandleW(nullptr), nullptr);
    if (h) {
        SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
        SendMessageW(h, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
                     MAKELPARAM(Scale(8), Scale(8)));
    }
    return h;
}

HWND MakeButton(HWND parent, int id, const std::wstring& text) {
    HWND h = CreateWindowExW(
        0, L"BUTTON", text.c_str(),
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS | BS_OWNERDRAW | WS_TABSTOP,
        0, 0, 10, 10, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        GetModuleHandleW(nullptr), nullptr);
    if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
    return h;
}

// ---------------------------------------------------------------------------
// 卡片构建
// ---------------------------------------------------------------------------
void DestroyCards() {
    for (auto& c : g_cards) {
        HWND hs[8] = {c.h_id, c.h_port, c.h_secret, c.h_rand,
                      c.h_server, c.h_client, c.h_stop, c.h_del};
        for (HWND h : hs) {
            if (h) DestroyWindow(h);
        }
    }
    g_cards.clear();
}

void LayoutAll(int width, int height);

void BuildCards() {
    DestroyCards();
    if (!g_mgr) return;
    HWND parent = g_card_canvas ? g_card_canvas : (g_card_view ? g_card_view : g_hwnd);
    p2ptun::AppConfig cfg = g_mgr->GetConfig();

    int index = 0;
    for (const auto& r : cfg.tunnels) {
        Card c;
        c.id = r.id;
        c.mode = r.mode.empty() ? "expose" : r.mode;

        int base_id = CARD_BASE + index * CARD_STRIDE;
        c.h_id     = MakeEdit(parent, base_id + CS_ID, r.id);
        c.h_port   = MakeEdit(parent, base_id + CS_PORT, p2ptun::ExtractPortOnly(r.port));
        c.h_secret = MakeEdit(parent, base_id + CS_SECRET,
                              r.secret.empty() ? cfg.default_secret : r.secret);
        c.h_rand   = MakeButton(parent, base_id + CS_RAND, L"随机");
        c.h_server = MakeButton(parent, base_id + CS_SERVER, L"服务端");
        c.h_client = MakeButton(parent, base_id + CS_CLIENT, L"客户端");
        c.h_stop   = MakeButton(parent, base_id + CS_STOP, L"停止");
        c.h_del    = MakeButton(parent, base_id + CS_DEL, L"×");
        EnableWindow(c.h_stop, FALSE);

        g_cards.push_back(c);
        ++index;
    }

    g_scroll = 0;
    RECT rc{};
    GetClientRect(g_hwnd, &rc);
    LayoutAll(rc.right, rc.bottom);
    if (g_card_canvas) InvalidateRect(g_card_canvas, nullptr, FALSE);
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

// ---------------------------------------------------------------------------
// 布局（绘制与控件定位共用同一套几何，保证对齐）
// ---------------------------------------------------------------------------
RECT MakeRect(int l, int t, int r, int b) {
    RECT rc;
    rc.left = l; rc.top = t; rc.right = r; rc.bottom = b;
    return rc;
}

struct CardMetrics {
    RECT lbl_id, ed_id, lbl_port, ed_port, btn_del;
    RECT lbl_secret, ed_secret, btn_rand;
    int status_y = 0;
    int status_h = 0;
    RECT btn_server, btn_client, btn_stop;
};

// 卡片内部几何：输入框坐标相对卡片视口子窗口；卡片坐标即视口坐标（已含滚动偏移）
// 统一表单网格：左标签列固定 48px + 8px 间距；输入框高 30px；行距 8px
CardMetrics ComputeCardMetrics(const RECT& rc) {
    CardMetrics m{};
    const int inner     = Scale(L_CARD_INNER);
    const int row1_y    = rc.top + Scale(14);
    const int field_h   = Scale(30);
    const int label_w   = Scale(48);
    const int label_gap = Scale(8);
    const int x0        = rc.left + inner;
    const int right     = rc.right - inner;
    const int field_x   = x0 + label_w + label_gap;

    // 第一行：ID 输入框（弹性宽度）+ 端口 + 删除
    m.lbl_id = MakeRect(x0, row1_y, x0 + label_w, row1_y + field_h);

    const int del_w = Scale(28);
    const int del_y = row1_y + (field_h - del_w) / 2;
    m.btn_del = MakeRect(right - del_w, del_y, right, del_y + del_w);

    const int port_w = Scale(84);
    m.ed_port = MakeRect(m.btn_del.left - Scale(8) - port_w, row1_y,
                         m.btn_del.left - Scale(8), row1_y + field_h);
    m.lbl_port = MakeRect(m.ed_port.left - label_gap - Scale(36), row1_y,
                          m.ed_port.left - label_gap, row1_y + field_h);
    m.ed_id = MakeRect(field_x, row1_y, m.lbl_port.left - Scale(14), row1_y + field_h);

    // 第二行：Secret + 随机
    const int row2_y = row1_y + field_h + Scale(8);
    m.lbl_secret = MakeRect(x0, row2_y, x0 + label_w, row2_y + field_h);
    const int rand_w = Scale(64);
    m.btn_rand = MakeRect(right - rand_w, row2_y, right, row2_y + field_h);
    m.ed_secret = MakeRect(field_x, row2_y, m.btn_rand.left - label_gap, row2_y + field_h);

    // 状态行
    m.status_y = row2_y + field_h + Scale(10);
    m.status_h = Scale(20);

    // 按钮行
    const int btn_y   = m.status_y + m.status_h + Scale(10);
    const int btn_h   = Scale(32);
    const int btn_gap = Scale(8);
    int bx = x0;
    m.btn_server = MakeRect(bx, btn_y, bx + Scale(96), btn_y + btn_h);
    bx = m.btn_server.right + btn_gap;
    m.btn_client = MakeRect(bx, btn_y, bx + Scale(96), btn_y + btn_h);
    bx = m.btn_client.right + btn_gap;
    m.btn_stop   = MakeRect(bx, btn_y, bx + Scale(76), btn_y + btn_h);
    return m;
}

void MoveCtrl(HWND h, int x, int y, int w, int hgt, bool visible) {
    if (!h) return;
    if (!visible) {
        if (IsWindowVisible(h)) ShowWindow(h, SW_HIDE);
        return;
    }
    if (!IsWindowVisible(h)) ShowWindow(h, SW_SHOWNOACTIVATE);
    SetWindowPos(h, nullptr, x, y, w, hgt, SWP_NOZORDER | SWP_NOACTIVATE);
}

void MoveCtrlRect(HWND h, const RECT& rc, bool visible) {
    MoveCtrl(h, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, visible);
}

// 仅在窗口尺寸/卡片数量变化时布置画布内各卡片与子控件（坐标固定，滚动时不挪动子控件）
void LayoutCardCanvas() {
    if (!g_card_canvas) return;
    const int pad      = Scale(L_PADX);
    const int card_w   = std::max(Scale(360), g_card_view_w);
    const int card_h   = Scale(L_CARD_H);
    const int card_gap = Scale(L_CARD_GAP);

    const int ctrl_count = static_cast<int>(g_cards.size()) * 8;
    HDWP hdwp = ctrl_count > 0 ? BeginDeferWindowPos(ctrl_count) : nullptr;
    const UINT flags = SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW;

    auto move_one = [&](HWND h, const RECT& rc) {
        if (!h) return;
        int x = rc.left;
        int y = rc.top;
        int w = rc.right - rc.left;
        int hgt = rc.bottom - rc.top;
        if (hdwp) {
            hdwp = DeferWindowPos(hdwp, h, nullptr, x, y, w, hgt, flags);
        } else {
            SetWindowPos(h, nullptr, x, y, w, hgt, flags);
        }
    };

    for (size_t i = 0; i < g_cards.size(); ++i) {
        Card& c = g_cards[i];
        int y = static_cast<int>(i) * (card_h + card_gap);
        c.rc = MakeRect(pad, y, pad + card_w, y + card_h);

        CardMetrics m = ComputeCardMetrics(c.rc);
        move_one(c.h_id,     m.ed_id);
        move_one(c.h_port,   m.ed_port);
        move_one(c.h_secret, m.ed_secret);
        move_one(c.h_rand,   m.btn_rand);
        move_one(c.h_del,    m.btn_del);
        move_one(c.h_server, m.btn_server);
        move_one(c.h_client, m.btn_client);
        move_one(c.h_stop,   m.btn_stop);
    }

    if (hdwp) EndDeferWindowPos(hdwp);
    InvalidateRect(g_card_canvas, nullptr, FALSE);
}

// 滚动时仅平移单一画布子窗口，不搬动任何子控件、不强制擦除重绘，消除滚动屏闪与残影
void ScrollCardsTo(int scroll_y) {
    if (!g_card_canvas) return;
    SetWindowPos(g_card_canvas, nullptr, 0, -scroll_y, 0, 0,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSIZE);
}

void LayoutAll(int width, int height) {
    if (!g_hwnd) return;
    if (width <= 0 || height <= 0) {
        RECT rc{};
        GetClientRect(g_hwnd, &rc);
        width = rc.right;
        height = rc.bottom;
    }
    g_client_w = width;
    g_client_h = height;

    const int pad = Scale(L_PADX);
    // 内容右边界：所有控件/卡片都对齐到这条线（再往右留给滚动条）
    int content_right = width - pad - Scale(L_SCROLL_W);
    if (content_right < pad + Scale(360)) content_right = pad + Scale(360);
    g_card_view_w = content_right - pad;

    // ---- 顶部：一行按钮（+ 新增隧道 / 下载 p2ptun / GH 发布页 … 清空 / 日志）----
    int row_y = Scale(13);
    int row_h = Scale(30);
    int gap   = Scale(8);
    MoveCtrl(g_btn_add, pad, row_y, Scale(112), row_h, true);
    int left_x = pad + Scale(112) + gap;
    MoveCtrl(g_btn_download, left_x, row_y, Scale(104), row_h, true);
    left_x += Scale(104) + gap;
    MoveCtrl(g_btn_releases, left_x, row_y, Scale(84), row_h, true);
    MoveCtrl(g_btn_log, content_right - Scale(72), row_y, Scale(72), row_h, true);
    MoveCtrl(g_btn_clear, content_right - Scale(72) - gap - Scale(56),
             row_y, Scale(56), row_h, g_show_log);

    // ---- 日志区 ----
    int log_h = g_show_log ? Scale(L_LOG_H) : 0;
    int log_y = height - Scale(12) - log_h;
    MoveCtrl(g_edt_log, pad, log_y, content_right - pad, log_h, g_show_log);

    // ---- 卡片视口 + 画布 ----
    int card_top = Scale(L_HDR_H) + Scale(8);
    int card_bottom = g_show_log ? (log_y - Scale(10)) : (height - Scale(12));
    g_card_top = card_top;
    g_card_bottom = card_bottom;
    g_card_area_h = card_bottom - card_top;
    if (g_card_area_h < Scale(40)) g_card_area_h = Scale(40);

    const int card_h = Scale(L_CARD_H);
    const int card_gap = Scale(L_CARD_GAP);

    int total = static_cast<int>(g_cards.size()) * (card_h + card_gap);
    int content_h = total > 0 ? total - card_gap : 0;
    int max_scroll = content_h - g_card_area_h;
    if (max_scroll < 0) max_scroll = 0;
    if (g_scroll > max_scroll) g_scroll = max_scroll;
    if (g_scroll < 0) g_scroll = 0;

    SCROLLINFO si{};
    si.cbSize = sizeof(si);
    si.fMask  = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin   = 0;
    si.nMax   = content_h > 0 ? (content_h - 1) : 0;
    si.nPage  = static_cast<UINT>(g_card_area_h);
    si.nPos   = g_scroll;
    SetScrollInfo(g_hwnd, SB_VERT, &si, TRUE);

    if (g_card_view) {
        SetWindowPos(g_card_view, nullptr, 0, card_top, width, g_card_area_h,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    if (g_card_canvas) {
        int canvas_h = std::max(g_card_area_h, content_h);
        SetWindowPos(g_card_canvas, nullptr, 0, -g_scroll, width, canvas_h,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }

    LayoutCardCanvas();
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

// ---------------------------------------------------------------------------
// 绘制
// ---------------------------------------------------------------------------
void FillRoundRect(HDC hdc, const RECT& rc, int radius, COLORREF fill, COLORREF border, int border_w) {
    HBRUSH br = CreateSolidBrush(fill);
    HPEN pen = CreatePen(PS_SOLID, border_w, border);
    HGDIOBJ old_br = SelectObject(hdc, br);
    HGDIOBJ old_pen = SelectObject(hdc, pen);
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);
    SelectObject(hdc, old_br);
    SelectObject(hdc, old_pen);
    DeleteObject(br);
    DeleteObject(pen);
}

void DrawTextIn(HDC hdc, const std::wstring& text, RECT rc, COLORREF color, HFONT font, UINT fmt) {
    HGDIOBJ old_font = SelectObject(hdc, font);
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, color);
    DrawTextW(hdc, text.c_str(), -1, &rc, fmt);
    SelectObject(hdc, old_font);
}

void DrawStatusDot(HDC hdc, int cx, int cy, int r, COLORREF color) {
    HBRUSH br = CreateSolidBrush(color);
    HPEN pen = CreatePen(PS_SOLID, 1, color);
    HGDIOBJ ob = SelectObject(hdc, br);
    HGDIOBJ op = SelectObject(hdc, pen);
    Ellipse(hdc, cx - r, cy - r, cx + r, cy + r);
    SelectObject(hdc, ob);
    SelectObject(hdc, op);
    DeleteObject(br);
    DeleteObject(pen);
}

// 主窗口只负责顶部 header（卡片、日志、顶部按钮各自是独立子窗口，互不覆盖）
void PaintAll(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);

    RECT client{};
    GetClientRect(hwnd, &client);
    int w = client.right;
    int h = client.bottom;
    if (w <= 0 || h <= 0) {
        EndPaint(hwnd, &ps);
        return;
    }

    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, w, h);
    HGDIOBJ old_bmp = SelectObject(mem, bmp);

    // 背景
    FillRect(mem, &client, g_brush_bg);

    // 顶部白底 + 分隔线
    RECT hdr{0, 0, w, Scale(L_HDR_H)};
    FillRect(mem, &hdr, g_brush_card);
    RECT hdr_line{0, Scale(L_HDR_H) - 1, w, Scale(L_HDR_H)};
    FillRect(mem, &hdr_line, g_brush_field);

    BitBlt(hdc, 0, 0, w, h, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old_bmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(hwnd, &ps);
}

// 卡片画布子窗口：仅对 ps.rcPaint 脏矩形做内存双缓冲绘制，滚动时只重绘新露出区域
void PaintCards(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);

    RECT client{};
    GetClientRect(hwnd, &client);
    RECT pr = ps.rcPaint;
    int pw = pr.right - pr.left;
    int ph = pr.bottom - pr.top;
    if (pw <= 0 || ph <= 0) {
        EndPaint(hwnd, &ps);
        return;
    }
    int w = client.right;

    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, pw, ph);
    HGDIOBJ old_bmp = SelectObject(mem, bmp);
    SetViewportOrgEx(mem, -pr.left, -pr.top, nullptr);

    FillRect(mem, &pr, g_brush_bg);

    const int pad    = Scale(L_PADX);
    const int radius = Scale(10);
    const int inner  = Scale(L_CARD_INNER);
    for (size_t i = 0; i < g_cards.size(); ++i) {
        const Card& c = g_cards[i];
        if (c.rc.bottom <= pr.top) continue;
        if (c.rc.top >= pr.bottom) continue;

        COLORREF border = CLR_CARD_LINE;
        int border_w = 1;
        if (c.running) {
            border = c.failed ? CLR_RED : CLR_GREEN;
            border_w = 2;
        }
        FillRoundRect(mem, c.rc, radius, CLR_CARD, border, border_w);

        CardMetrics m = ComputeCardMetrics(c.rc);

        // 标签（ID / 端口 / Secret）：与输入框内文字基线对齐（上移 2px 抵消 EDIT 控件内部行高差）
        RECT lid = m.lbl_id, lport = m.lbl_port, lsec = m.lbl_secret;
        lid.top -= Scale(2);    lid.bottom -= Scale(2);
        lport.top -= Scale(2);  lport.bottom -= Scale(2);
        lsec.top -= Scale(2);   lsec.bottom -= Scale(2);
        DrawTextIn(mem, L"ID", lid, CLR_TEXT_DIM, g_font_small,
                   DT_SINGLELINE | DT_VCENTER | DT_LEFT);
        DrawTextIn(mem, L"端口", lport, CLR_TEXT_DIM, g_font_small,
                   DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
        DrawTextIn(mem, L"Secret", lsec, CLR_TEXT_DIM, g_font_small,
                   DT_SINGLELINE | DT_VCENTER | DT_LEFT);

        // 状态行
        int sy = m.status_y;
        COLORREF dot = CLR_TEXT_FAINT;
        if (c.running) dot = c.failed ? CLR_RED : CLR_GREEN;

        int dot_cx = c.rc.left + inner + Scale(4);
        DrawStatusDot(mem, dot_cx, sy + m.status_h / 2, Scale(4), dot);

        std::string status = c.status;
        if (status.empty()) status = "已停止";
        if (c.running && !c.mode.empty()) {
            status = (c.mode == "connect" ? "客户端 · " : "服务端 · ") + status;
        }
        RECT st = MakeRect(c.rc.left + inner + Scale(16), sy,
                           c.rc.right - inner - Scale(128), sy + m.status_h);
        DrawTextIn(mem, ToW(status), st,
                   c.running ? CLR_TEXT : CLR_TEXT_DIM, g_font,
                   DT_SINGLELINE | DT_VCENTER | DT_LEFT | DT_END_ELLIPSIS);

        if (!c.traffic.empty()) {
            RECT tr = MakeRect(c.rc.right - inner - Scale(120), sy,
                               c.rc.right - inner, sy + m.status_h);
            DrawTextIn(mem, ToW(c.traffic), tr, CLR_TEXT_FAINT, g_font_small,
                       DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
        }
    }

    // 空状态
    if (g_cards.empty()) {
        RECT empty = MakeRect(pad, Scale(40), w - pad - Scale(L_SCROLL_W), Scale(80));
        DrawTextIn(mem, L"还没有隧道。点上方「+ 新增隧道」开始。", empty, CLR_TEXT_FAINT,
                   g_font, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
    }

    SetViewportOrgEx(mem, 0, 0, nullptr);
    BitBlt(hdc, pr.left, pr.top, pw, ph, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old_bmp);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(hwnd, &ps);
    (void)inner;
}

// ---------------------------------------------------------------------------
// 按钮自绘
// ---------------------------------------------------------------------------
void DrawOwnButton(const DRAWITEMSTRUCT* dis) {
    HDC hdc = dis->hDC;
    RECT rc = dis->rcItem;
    int id = static_cast<int>(dis->CtlID);
    int card_index = -1;
    int slot = -1;
    if (id >= CARD_BASE) {
        int off = id - CARD_BASE;
        card_index = off / CARD_STRIDE;
        slot = off % CARD_STRIDE;
    }

    bool disabled = (dis->itemState & ODS_DISABLED) != 0;
    bool pressed  = (dis->itemState & ODS_SELECTED) != 0;

    const Card* card = nullptr;
    if (card_index >= 0 && card_index < static_cast<int>(g_cards.size())) {
        card = &g_cards[static_cast<size_t>(card_index)];
    }

    COLORREF bg = CLR_GRAY_BTN;
    COLORREF fg = CLR_TEXT;
    COLORREF border = CLR_GRAY_LINE;
    int border_w = 1;
    bool fill_background_transparent = false;
    std::wstring text;

    switch (slot) {
        case CS_SERVER: {
            bool active = card && card->running && card->mode == "expose";
            text = L"服务端";
            if (active) {
                bg = pressed ? CLR_GREEN_D : CLR_GREEN;
                fg = RGB(255, 255, 255);
                border = bg;
            } else {
                // 未运行时不预选「服务端」，保持中性按钮外观
                bg = pressed ? RGB(0xEC, 0xEE, 0xF1) : RGB(255, 255, 255);
                fg = CLR_TEXT;
                border = CLR_GRAY_LINE;
            }
            break;
        }
        case CS_CLIENT: {
            bool active = card && card->running && card->mode == "connect";
            text = L"客户端";
            if (active) {
                bg = pressed ? CLR_GREEN_D : CLR_GREEN;
                fg = RGB(255, 255, 255);
                border = bg;
            } else {
                bg = pressed ? RGB(0xEC, 0xEE, 0xF1) : RGB(255, 255, 255);
                fg = CLR_TEXT;
                border = CLR_GRAY_LINE;
            }
            break;
        }
        case CS_STOP: {
            text = L"停止";
            if (!card || !card->running) {
                // 停止状态本身就是当前状态：高亮「停止」，不用禁用灰
                bg = CLR_PRIMARY;
                fg = RGB(255, 255, 255);
                border = CLR_PRIMARY;
                disabled = false;
            } else {
                bg = pressed ? CLR_RED_D : CLR_RED;
                fg = RGB(255, 255, 255);
                border = bg;
            }
            break;
        }
        case CS_RAND: {
            text = L"随机";
            bg = pressed ? RGB(0xE6, 0xE9, 0xED) : RGB(0xFF, 0xFF, 0xFF);
            fg = CLR_TEXT_DIM;
            border = CLR_GRAY_LINE;
            break;
        }
        case CS_DEL: {
            text = L"×";
            fill_background_transparent = true;
            bg = CLR_CARD;
            fg = CLR_TEXT_FAINT;
            border = bg;
            break;
        }
        default: {
            // 顶部按钮
            if (id == IDC_BTN_ADD) {
                text = L"+ 新增隧道";
                bg = pressed ? CLR_PRIMARY_D : CLR_PRIMARY;
                fg = RGB(255, 255, 255);
                border = bg;
            } else {
                text = L"";
                bg = pressed ? RGB(0xEC, 0xEE, 0xF1) : RGB(255, 255, 255);
                fg = CLR_TEXT_DIM;
                border = CLR_GRAY_LINE;
            }
            break;
        }
    }

    // 顶部次级按钮文字（下载 / GH 发布页 / 日志 / 清空）
    if (slot < 0) {
        if (id == IDC_BTN_LOG) {
            text = g_show_log ? L"收起日志" : L"日志";
        } else if (id == IDC_BTN_CLEAR_LOG) {
            text = L"清空";
        } else if (id == IDC_BTN_DOWNLOAD) {
            if (g_downloading.load()) {
                int pct = g_download_percent.load();
                if (pct >= 0) {
                    wchar_t buf[32] = {};
                    wsprintfW(buf, L"下载中 %d%%", pct);
                    text = buf;
                } else {
                    text = L"下载中...";
                }
            } else {
                text = L"下载 p2ptun";
            }
        } else if (id == IDC_BTN_RELEASES) {
            text = L"GH 发布页";
        }
    }

    if (disabled) {
        if (id == IDC_BTN_DOWNLOAD && g_downloading.load()) {
            // 下载中按钮被禁用，但保留可读样式（文字显示进度）
        } else {
            bg = CLR_GRAY_BTN;
            fg = CLR_TEXT_FAINT;
            border = CLR_GRAY_BTN;
            fill_background_transparent = false;
        }
    }

    int bw = rc.right - rc.left;
    int bh = rc.bottom - rc.top;
    if (bw <= 0 || bh <= 0) return;

    HDC mem = CreateCompatibleDC(hdc);
    HBITMAP bmp = CreateCompatibleBitmap(hdc, bw, bh);
    HGDIOBJ old_bmp = SelectObject(mem, bmp);
    RECT local_rc = MakeRect(0, 0, bw, bh);

    int radius = Scale(6);

    if (fill_background_transparent) {
        // 透明按钮：用父窗口底色填充
        FillRect(mem, &local_rc, g_brush_card);
        // 悬停/按下时给一点背景
        if (pressed) {
            FillRoundRect(mem, local_rc, radius, RGB(0xFE, 0xE2, 0xE2), RGB(0xFE, 0xE2, 0xE2), 1);
            fg = CLR_RED;
        }
        SetBkMode(mem, TRANSPARENT);
        HGDIOBJ old_font = SelectObject(mem, g_font_bold);
        SetTextColor(mem, fg);
        DrawTextW(mem, text.c_str(), -1, &local_rc, DT_SINGLELINE | DT_VCENTER | DT_CENTER);
        SelectObject(mem, old_font);
    } else {
        FillRect(mem, &local_rc, g_brush_card);
        FillRoundRect(mem, local_rc, radius, bg, border, border_w);

        SetBkMode(mem, TRANSPARENT);
        HGDIOBJ old_font = SelectObject(mem, g_font);
        SetTextColor(mem, fg);
        RECT tr = local_rc;
        if (pressed) OffsetRect(&tr, 0, 1);
        DrawTextW(mem, text.c_str(), -1, &tr,
                  DT_SINGLELINE | DT_VCENTER | DT_CENTER | DT_END_ELLIPSIS);
        SelectObject(mem, old_font);
    }

    BitBlt(hdc, rc.left, rc.top, bw, bh, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old_bmp);
    DeleteObject(bmp);
    DeleteDC(mem);
}

// ---------------------------------------------------------------------------
// 配置操作
// ---------------------------------------------------------------------------
void RefreshStatuses() {
    if (!g_mgr || !g_hwnd) return;
    std::vector<p2ptun::TunnelRowView> rows = g_mgr->GetRowViews();

    if (rows.size() != g_cards.size()) {
        BuildCards();
        return;
    }

    bool changed = false;
    for (size_t i = 0; i < rows.size(); ++i) {
        Card& c = g_cards[i];
        bool run = rows[i].running;
        bool failed = (rows[i].status_text.find("异常") != std::string::npos);
        std::string st = StripEmoji(rows[i].status_text);
        if (st.empty()) st = run ? "运行中" : "已停止";
        if (st == "未运行") st = "已停止";
        std::string tr = rows[i].traffic_text;
        std::string md = rows[i].mode;

        if (c.running != run || c.failed != failed || c.status != st ||
            c.traffic != tr || c.mode != md) {
            c.running = run;
            c.failed = failed;
            c.status = st;
            c.traffic = tr;
            c.mode = md;
            EnableWindow(c.h_stop, run ? TRUE : FALSE);
            InvalidateRect(c.h_server, nullptr, FALSE);
            InvalidateRect(c.h_client, nullptr, FALSE);
            InvalidateRect(c.h_stop, nullptr, FALSE);
            if (g_card_canvas) InvalidateRect(g_card_canvas, &c.rc, FALSE);
            changed = true;
        }
    }
    (void)changed;
}

// 把某张卡片的编辑框写回配置（不启动）
bool ApplyCardToConfig(size_t index, p2ptun::TunnelRule& out_rule, std::string& out_err) {
    if (!g_mgr || index >= g_cards.size()) {
        out_err = "无效的隧道索引";
        return false;
    }
    Card& c = g_cards[index];
    std::string new_id = GetCtrlTextU8(c.h_id);
    std::string port   = GetCtrlTextU8(c.h_port);
    std::string secret = GetCtrlTextU8(c.h_secret);

    if (new_id.empty()) {
        out_err = "隧道 ID 不能为空";
        return false;
    }
    if (port.empty()) {
        out_err = "端口不能为空";
        return false;
    }

    p2ptun::AppConfig cfg = g_mgr->GetConfig();
    p2ptun::TunnelRule rule;
    bool found = false;
    for (const auto& r : cfg.tunnels) {
        if (r.id == c.id) { rule = r; found = true; break; }
    }
    if (!found) rule = p2ptun::TunnelRule{};
    if (secret.empty()) {
        secret = p2ptun::GenerateRandomSecret();
        SetCtrlTextU8(c.h_secret, secret);
    }

    std::string old_id = rule.id.empty() ? c.id : rule.id;
    rule.id     = new_id;
    rule.name   = new_id;
    rule.port   = port;
    rule.secret = secret;

    std::string out_id;
    if (!g_mgr->AddOrUpdateRule(rule, false, out_id, out_err)) {
        return false;
    }
    if (!old_id.empty() && old_id != out_id) {
        std::string derr;
        g_mgr->DeleteRule(old_id, derr);
    }
    c.id = out_id;
    out_rule = rule;
    out_rule.id = out_id;
    out_rule.name = out_id;
    out_rule.secret = secret;
    return true;
}

void StartCard(size_t index, const char* mode) {
    if (!g_mgr || index >= g_cards.size()) return;

    p2ptun::TunnelRule rule;
    std::string err;
    if (!ApplyCardToConfig(index, rule, err)) {
        MessageBoxW(g_hwnd, ToW(err).c_str(), L"无法启动", MB_OK | MB_ICONWARNING);
        return;
    }

    rule.mode = mode;
    std::string out_id;
    if (!g_mgr->AddOrUpdateRule(rule, true, out_id, err)) {
        MessageBoxW(g_hwnd, ToW(err).c_str(), L"启动失败", MB_OK | MB_ICONERROR);
    }
    RefreshStatuses();
}

void StopCard(size_t index) {
    if (!g_mgr || index >= g_cards.size()) return;
    std::string err;
    if (!g_mgr->StopTunnel(g_cards[index].id, err)) {
        MessageBoxW(g_hwnd, ToW(err).c_str(), L"停止失败", MB_OK | MB_ICONERROR);
    }
    RefreshStatuses();
}

void DeleteCard(size_t index) {
    if (!g_mgr || index >= g_cards.size()) return;
    std::string id = g_cards[index].id;
    std::wstring msg = L"删除隧道 " + ToW(id) + L" ?";
    if (MessageBoxW(g_hwnd, msg.c_str(), L"确认删除",
                    MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) {
        return;
    }
    std::string err;
    g_mgr->DeleteRule(id, err);
    BuildCards();
}

void AddCard() {
    if (!g_mgr) return;
    p2ptun::TunnelRule rule;
    rule.id     = p2ptun::GenerateRandomTunnelId();
    rule.name   = rule.id;
    rule.port   = "3389";
    rule.secret = p2ptun::GenerateRandomSecret();
    rule.mode   = "expose";

    std::string out_id, err;
    if (!g_mgr->AddOrUpdateRule(rule, false, out_id, err)) {
        MessageBoxW(g_hwnd, ToW(err).c_str(), L"新增失败", MB_OK | MB_ICONERROR);
        return;
    }
    BuildCards();

    // 滚到最底部并聚焦新卡片的端口框
    if (!g_cards.empty()) {
        int card_h = Scale(L_CARD_H) + Scale(L_CARD_GAP);
        int total = static_cast<int>(g_cards.size()) * card_h - Scale(L_CARD_GAP);
        g_scroll = std::max(0, total - g_card_area_h);
        RECT rc{};
        GetClientRect(g_hwnd, &rc);
        LayoutAll(rc.right, rc.bottom);
        HWND target = g_cards.back().h_port;
        if (target) {
            SetFocus(target);
            SendMessageW(target, EM_SETSEL, 0, -1);
        }
    }
}

void ToggleLog() {
    g_show_log = !g_show_log;
    RECT rc{};
    GetClientRect(g_hwnd, &rc);
    LayoutAll(rc.right, rc.bottom);
    if (g_hwnd) InvalidateRect(g_hwnd, nullptr, TRUE);
}

void SyncLogText() {
    if (!g_mgr || !g_edt_log || !g_show_log) return;
    std::string text = g_mgr->Logs().GetText(200, "\r\n");
    std::wstring w = ToW(text);
    int len = GetWindowTextLengthW(g_edt_log);
    std::wstring cur(static_cast<size_t>(len + 1), L'\0');
    if (len > 0) GetWindowTextW(g_edt_log, &cur[0], len + 1);
    cur.resize(static_cast<size_t>(len));
    if (cur != w) {
        SetWindowTextW(g_edt_log, w.c_str());
        SendMessageW(g_edt_log, WM_VSCROLL, SB_BOTTOM, 0);
    }
}

// ---------------------------------------------------------------------------
// p2ptun 自动下载（GitHub Releases 最新版）
// ---------------------------------------------------------------------------
const wchar_t* const kP2PTunReleasesPage = L"https://github.com/Hana-ame/p2ptun/releases";
const wchar_t* const kP2PTunFallbackUrl  = L"https://github.com/Hana-ame/p2ptun/releases/latest/download/p2ptun_windows_amd64.exe";

struct DownloadResult {
    bool ok = false;
    std::wstring message;
};

std::wstring GetExeDir() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L"";
    std::wstring p(buf, n);
    size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"" : p.substr(0, slash + 1);
}

std::wstring ResolveP2PTunDownloadTarget() {
    std::string configured;
    if (g_mgr) configured = p2ptun::Trim(g_mgr->GetConfig().p2ptun_path);
    if (configured.empty()) configured = "p2ptun.exe";
    if (configured.find(':') == std::string::npos &&
        configured.find('\\') == std::string::npos &&
        configured.find('/') == std::string::npos) {
        return GetExeDir() + ToW(configured);
    }
    return ToW(configured);
}

struct WinHttpHandle {
    HINTERNET h = nullptr;
    ~WinHttpHandle() { if (h) WinHttpCloseHandle(h); }
};

HINTERNET OpenWinHttpSession() {
    HINTERNET h = WinHttpOpen(L"p2ptun-manager/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!h) {
        h = WinHttpOpen(L"p2ptun-manager/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (h) WinHttpSetTimeouts(h, 15000, 15000, 30000, 30000);
    return h;
}

// 在 GitHub releases JSON 里找 "key":"value"（足够解析我们关心的字段）
std::string JsonStringValueAfter(const std::string& json, const std::string& key,
                                 size_t from, size_t& next_pos) {
    next_pos = from;
    std::string needle = "\"" + key + "\"";
    size_t k = json.find(needle, from);
    if (k == std::string::npos) return "";
    size_t colon = json.find(':', k + needle.size());
    if (colon == std::string::npos) return "";
    size_t q = colon + 1;
    while (q < json.size() && (json[q] == ' ' || json[q] == '\t' ||
                               json[q] == '\r' || json[q] == '\n')) {
        ++q;
    }
    if (q >= json.size() || json[q] != '"') {
        next_pos = colon + 1;
        return "";
    }
    std::string out;
    ++q;
    while (q < json.size() && json[q] != '"') {
        if (json[q] == '\\' && q + 1 < json.size()) {
            char c = json[q + 1];
            if (c == 'u') {
                q += 6;
                continue;
            }
            if (c == 'n') out.push_back('\n');
            else if (c == 't') out.push_back('\t');
            else out.push_back(c);
            q += 2;
            continue;
        }
        out.push_back(json[q]);
        ++q;
    }
    next_pos = (q < json.size()) ? q + 1 : json.size();
    return out;
}

bool HttpGetToString(const wchar_t* host, const wchar_t* path, bool secure,
                     std::string& out_body, DWORD& out_status) {
    out_body.clear();
    out_status = 0;
    WinHttpHandle session;
    session.h = OpenWinHttpSession();
    if (!session.h) return false;

    WinHttpHandle connect;
    connect.h = WinHttpConnect(session.h, host,
                               secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT, 0);
    if (!connect.h) return false;

    WinHttpHandle request;
    request.h = WinHttpOpenRequest(connect.h, L"GET", path, nullptr, WINHTTP_NO_REFERER,
                                   WINHTTP_DEFAULT_ACCEPT_TYPES,
                                   secure ? WINHTTP_FLAG_SECURE : 0);
    if (!request.h) return false;

    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
    WinHttpAddRequestHeaders(request.h,
        L"User-Agent: p2ptun-manager\r\nAccept: application/vnd.github+json\r\n",
        static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

    if (!WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0)) return false;
    if (!WinHttpReceiveResponse(request.h, nullptr)) return false;

    DWORD status = 0;
    DWORD status_size = sizeof(status);
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX);
    out_status = status;
    if (status != 200) return false;

    for (;;) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(request.h, &avail) || avail == 0) break;
        std::string chunk(avail, '\0');
        DWORD got = 0;
        if (!WinHttpReadData(request.h, &chunk[0], avail, &got) || got == 0) break;
        chunk.resize(got);
        out_body.append(chunk);
        if (out_body.size() > 4 * 1024 * 1024) break;
    }
    return true;
}

// 调 GitHub API 拿最新 release 的 tag 与 Windows amd64 资源地址；失败返回 false（调用方走兜底直链）
bool FetchLatestP2PTunRelease(std::string& out_tag, std::string& out_url) {
    out_tag.clear();
    out_url.clear();
    std::string body;
    DWORD status = 0;
    if (!HttpGetToString(L"api.github.com", L"/repos/Hana-ame/p2ptun/releases/latest",
                         true, body, status)) {
        return false;
    }
    size_t pos = 0;
    out_tag = JsonStringValueAfter(body, "tag_name", 0, pos);
    pos = 0;
    for (;;) {
        size_t next = 0;
        std::string url = JsonStringValueAfter(body, "browser_download_url", pos, next);
        if (url.empty()) break;
        pos = next;
        std::string lower = p2ptun::ToLower(url);
        if (lower.find("windows") != std::string::npos &&
            lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".exe") == 0) {
            out_url = url;
            break;
        }
    }
    return !out_url.empty();
}

bool DownloadFileToPath(const std::wstring& url, const std::wstring& target_path,
                        HWND notify_hwnd, std::string& out_err) {
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    wchar_t url_path[2048] = {};
    wchar_t extra[1024] = {};
    uc.lpszHostName = host; uc.dwHostNameLength = 256;
    uc.lpszUrlPath = url_path; uc.dwUrlPathLength = 2048;
    uc.lpszExtraInfo = extra; uc.dwExtraInfoLength = 1024;
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
        out_err = "URL 解析失败";
        return false;
    }
    std::wstring path = url_path;
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength > 0 && extra[0]) path += extra;

    WinHttpHandle session;
    session.h = OpenWinHttpSession();
    if (!session.h) { out_err = "WinHTTP 初始化失败"; return false; }

    WinHttpHandle connect;
    connect.h = WinHttpConnect(session.h, uc.lpszHostName, uc.nPort, 0);
    if (!connect.h) { out_err = "无法连接 GitHub"; return false; }

    WinHttpHandle request;
    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    request.h = WinHttpOpenRequest(connect.h, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                   WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request.h) { out_err = "创建请求失败"; return false; }

    DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(request.h, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy));
    WinHttpAddRequestHeaders(request.h,
        L"User-Agent: p2ptun-manager\r\nAccept: application/octet-stream\r\n",
        static_cast<DWORD>(-1), WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

    if (!WinHttpSendRequest(request.h, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.h, nullptr)) {
        out_err = "无法连接 GitHub（请检查网络或代理）";
        return false;
    }

    DWORD status = 0;
    DWORD status_size = sizeof(status);
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX);
    if (status != 200) {
        out_err = "服务器返回 HTTP " + std::to_string(status);
        return false;
    }

    DWORD content_length = 0;
    DWORD cl_size = sizeof(content_length);
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_CONTENT_LENGTH | WINHTTP_QUERY_FLAG_NUMBER,
                        WINHTTP_HEADER_NAME_BY_INDEX, &content_length, &cl_size, WINHTTP_NO_HEADER_INDEX);

    std::wstring tmp_path = target_path + L".download";
    HANDLE hf = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        out_err = "无法创建临时文件 " + ToU8(tmp_path);
        return false;
    }

    uint64_t total_written = 0;
    char head[2] = {0, 0};
    int last_percent = -1;
    bool ok = true;
    std::string err;
    for (;;) {
        if (g_stopping.load()) { ok = false; err = "已取消"; break; }
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(request.h, &avail)) {
            ok = false; err = "下载中断"; break;
        }
        if (avail == 0) break;
        if (avail > 1024 * 1024) avail = 1024 * 1024;
        std::string chunk(avail, '\0');
        DWORD got = 0;
        if (!WinHttpReadData(request.h, &chunk[0], avail, &got) || got == 0) {
            ok = false; err = "读取数据失败"; break;
        }
        if (total_written == 0 && got >= 2) {
            head[0] = chunk[0];
            head[1] = chunk[1];
        }
        DWORD written = 0;
        if (!WriteFile(hf, chunk.data(), got, &written, nullptr) || written != got) {
            ok = false; err = "写入文件失败"; break;
        }
        total_written += got;
        if (content_length > 0) {
            int pct = static_cast<int>(total_written * 100 / content_length);
            if (pct > 100) pct = 100;
            if (pct != last_percent) {
                last_percent = pct;
                g_download_percent.store(pct);
                if (notify_hwnd && IsWindow(notify_hwnd)) {
                    PostMessageW(notify_hwnd, WM_APP_DOWNLOAD_PROGRESS,
                                 static_cast<WPARAM>(pct), 0);
                }
            }
        }
    }
    CloseHandle(hf);

    if (ok && (total_written < 1024 || head[0] != 'M' || head[1] != 'Z')) {
        ok = false;
        err = "下载内容不是有效的 Windows 可执行文件";
    }
    if (!ok) {
        DeleteFileW(tmp_path.c_str());
        out_err = err.empty() ? "下载失败" : err;
        return false;
    }
    if (!MoveFileExW(tmp_path.c_str(), target_path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD e = GetLastError();
        DeleteFileW(tmp_path.c_str());
        out_err = "无法覆盖 " + ToU8(target_path) +
                  "（可能 p2ptun.exe 正在运行，请先停止所有隧道），错误码 " + std::to_string(e);
        return false;
    }
    return true;
}

void RunP2PTunDownload(HWND hwnd, std::wstring target_path) {
    std::string tag;
    std::string url;
    std::string err;

    if (!FetchLatestP2PTunRelease(tag, url)) {
        url = ToU8(kP2PTunFallbackUrl);
        tag.clear();
    }

    bool ok = DownloadFileToPath(ToW(url), target_path, hwnd, err);
    auto* res = new DownloadResult();
    res->ok = ok;
    if (ok) {
        std::wstring msg = L"最新版 p2ptun";
        if (!tag.empty()) msg += L"（" + ToW(tag) + L"）";
        msg += L" 已下载到：\n" + target_path;
        res->message = msg;
    } else {
        res->message = L"下载最新 p2ptun 失败：\n" + ToW(err);
    }
    if (!PostMessageW(hwnd, WM_APP_DOWNLOAD_DONE, 0, reinterpret_cast<LPARAM>(res))) {
        delete res;
    }
}

void StartDownloadP2PTun() {
    if (!g_hwnd) return;
    if (g_downloading.exchange(true)) return;
    g_download_percent.store(-1);
    if (g_btn_download) {
        EnableWindow(g_btn_download, FALSE);
        InvalidateRect(g_btn_download, nullptr, FALSE);
    }
    if (g_mgr) g_mgr->Logs().Append("下载", "开始从 GitHub Releases 下载最新 p2ptun.exe ...");
    std::wstring target = ResolveP2PTunDownloadTarget();
    HWND hwnd = g_hwnd;
    std::thread([hwnd, target]() { RunP2PTunDownload(hwnd, target); }).detach();
}

void OpenP2PTunReleasesPage() {
    HINSTANCE r = ShellExecuteW(nullptr, L"open", kP2PTunReleasesPage, nullptr, nullptr, SW_SHOWNORMAL);
    if (reinterpret_cast<INT_PTR>(r) <= 32) {
        MessageBoxW(g_hwnd, L"无法打开浏览器：\nhttps://github.com/Hana-ame/p2ptun/releases",
                    L"打开失败", MB_OK | MB_ICONWARNING);
    }
}

// ---------------------------------------------------------------------------
// 命令处理
// ---------------------------------------------------------------------------
void HandleCommand(HWND hwnd, int id, int notify_code) {
    if (id >= CARD_BASE) {
        int off = id - CARD_BASE;
        int index = off / CARD_STRIDE;
        int slot = off % CARD_STRIDE;
        if (index < 0 || index >= static_cast<int>(g_cards.size())) return;
        if (notify_code != BN_CLICKED) return;

        switch (slot) {
            case CS_RAND: {
                Card& c = g_cards[static_cast<size_t>(index)];
                SetCtrlTextU8(c.h_secret, p2ptun::GenerateRandomSecret());
                SendMessageW(c.h_secret, EM_SETSEL, 0, -1);
                return;
            }
            case CS_SERVER: StartCard(static_cast<size_t>(index), "expose");  break;
            case CS_CLIENT: StartCard(static_cast<size_t>(index), "connect"); break;
            case CS_STOP:   StopCard(static_cast<size_t>(index));             break;
            case CS_DEL:    DeleteCard(static_cast<size_t>(index));           break;
            default: break;
        }
        return;
    }

    switch (id) {
        case IDC_BTN_ADD:
            if (notify_code == BN_CLICKED) AddCard();
            break;
        case IDC_BTN_LOG:
            if (notify_code == BN_CLICKED) ToggleLog();
            break;
        case IDC_BTN_CLEAR_LOG:
            if (notify_code == BN_CLICKED && g_mgr) {
                g_mgr->Logs().Clear();
                if (g_edt_log) SetWindowTextW(g_edt_log, L"");
            }
            break;
        case IDC_BTN_DOWNLOAD:
            if (notify_code == BN_CLICKED) StartDownloadP2PTun();
            break;
        case IDC_BTN_RELEASES:
            if (notify_code == BN_CLICKED) OpenP2PTunReleasesPage();
            break;
        default:
            break;
    }
}

// ---------------------------------------------------------------------------
// 卡片视口子窗口过程（仅负责裁剪视口与兜底背景）
// ---------------------------------------------------------------------------
LRESULT CALLBACK CardViewProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC hdc = BeginPaint(hwnd, &ps);
            FillRect(hdc, &ps.rcPaint, g_brush_bg);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_MOUSEWHEEL:
            if (g_hwnd) return SendMessageW(g_hwnd, WM_MOUSEWHEEL, wParam, lParam);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// 卡片画布子窗口过程（绘制卡片、转发子控件消息）
// ---------------------------------------------------------------------------
LRESULT CALLBACK CardCanvasProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            PaintCards(hwnd);
            return 0;
        case WM_DRAWITEM: {
            const DRAWITEMSTRUCT* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            if (dis) DrawOwnButton(dis);
            return TRUE;
        }
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetTextColor(hdc, CLR_TEXT);
            SetBkColor(hdc, CLR_FIELD);
            return reinterpret_cast<LRESULT>(g_brush_field);
        }
        case WM_COMMAND:
            if (g_hwnd) SendMessageW(g_hwnd, WM_COMMAND, wParam, lParam);
            return 0;
        case WM_MOUSEWHEEL:
            if (g_hwnd) return SendMessageW(g_hwnd, WM_MOUSEWHEEL, wParam, lParam);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// 主窗口过程
// ---------------------------------------------------------------------------
LRESULT CALLBACK MainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            g_hwnd = hwnd;
            UpdateDpiFromWindow(hwnd);
            CreateUiResources();

            g_card_view = CreateWindowExW(
                WS_EX_CONTROLPARENT, L"P2PTunCardViewClass", L"",
                WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                0, 0, 10, 10, hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!g_card_view) return -1;

            g_card_canvas = CreateWindowExW(
                WS_EX_CONTROLPARENT, L"P2PTunCardCanvasClass", L"",
                WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                0, 0, 10, 10, g_card_view, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!g_card_canvas) return -1;

            g_btn_add    = MakeButton(hwnd, IDC_BTN_ADD, L"+ 新增隧道");
            g_btn_download = MakeButton(hwnd, IDC_BTN_DOWNLOAD, L"下载 p2ptun");
            g_btn_releases = MakeButton(hwnd, IDC_BTN_RELEASES, L"GH 发布页");
            g_btn_log    = MakeButton(hwnd, IDC_BTN_LOG, L"日志");
            g_edt_log    = CreateWindowExW(
                0, L"EDIT", L"",
                WS_CHILD | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
                0, 0, 10, 10, hwnd,
                reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_EDT_LOG)),
                GetModuleHandleW(nullptr), nullptr);
            if (g_edt_log) {
                SendMessageW(g_edt_log, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_small), TRUE);
            }
            g_btn_clear = MakeButton(hwnd, IDC_BTN_CLEAR_LOG, L"清空");

            BuildCards();
            return 0;
        }

        case WM_DPICHANGED: {
            UpdateDpiFromWindow(hwnd);
            DestroyUiResources();
            CreateUiResources();
            // 重新给所有控件换字体
            for (auto& c : g_cards) {
                HWND hs[8] = {c.h_id, c.h_port, c.h_secret, c.h_rand,
                              c.h_server, c.h_client, c.h_stop, c.h_del};
                for (HWND h : hs) {
                    if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
                }
            }
            HWND tops[5] = {g_btn_add, g_btn_download, g_btn_releases, g_btn_log, g_btn_clear};
            for (HWND h : tops) {
                if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(g_font), TRUE);
            }
            if (g_edt_log) SendMessageW(g_edt_log, WM_SETFONT, reinterpret_cast<WPARAM>(g_font_small), TRUE);

            RECT* suggested = reinterpret_cast<RECT*>(lParam);
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                         suggested->right - suggested->left,
                         suggested->bottom - suggested->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            LayoutAll(rc.right, rc.bottom);
            InvalidateRect(hwnd, nullptr, TRUE);
            return 0;
        }

        case WM_SIZE: {
            if (wParam != SIZE_MINIMIZED) {
                LayoutAll(LOWORD(lParam), HIWORD(lParam));
            }
            return 0;
        }

        case WM_EXITSIZEMOVE: {
            if (g_card_canvas) InvalidateRect(g_card_canvas, nullptr, FALSE);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }

        case WM_GETMINMAXINFO: {
            MINMAXINFO* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = Scale(560);
            mmi->ptMinTrackSize.y = Scale(380);
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_PAINT:
            PaintAll(hwnd);
            return 0;

        case WM_DRAWITEM: {
            const DRAWITEMSTRUCT* dis = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            if (dis) DrawOwnButton(dis);
            return TRUE;
        }

        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC: {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            HWND ctrl = reinterpret_cast<HWND>(lParam);
            if (ctrl == g_edt_log) {
                SetTextColor(hdc, CLR_TEXT_DIM);
                SetBkColor(hdc, CLR_CARD);
                return reinterpret_cast<LRESULT>(g_brush_white);
            }
            SetTextColor(hdc, CLR_TEXT);
            SetBkColor(hdc, CLR_FIELD);
            return reinterpret_cast<LRESULT>(g_brush_field);
        }

        case WM_VSCROLL: {
            SCROLLINFO si{};
            si.cbSize = sizeof(si);
            si.fMask = SIF_ALL;
            GetScrollInfo(hwnd, SB_VERT, &si);
            int pos = si.nPos;
            switch (LOWORD(wParam)) {
                case SB_LINEUP:   pos -= Scale(30); break;
                case SB_LINEDOWN: pos += Scale(30); break;
                case SB_PAGEUP:   pos -= static_cast<int>(si.nPage); break;
                case SB_PAGEDOWN: pos += static_cast<int>(si.nPage); break;
                case SB_THUMBTRACK:
                case SB_THUMBPOSITION: pos = si.nTrackPos; break;
                case SB_TOP:      pos = si.nMin; break;
                case SB_BOTTOM:   pos = si.nMax; break;
                default: return 0;
            }
            int max_pos = std::max(si.nMin, si.nMax - static_cast<int>(si.nPage) + 1);
            if (pos > max_pos) pos = max_pos;
            if (pos < si.nMin) pos = si.nMin;
            if (pos != g_scroll) {
                g_scroll = pos;
                SetScrollPos(hwnd, SB_VERT, g_scroll, TRUE);
                ScrollCardsTo(g_scroll);
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            SCROLLINFO si{};
            si.cbSize = sizeof(si);
            si.fMask = SIF_ALL;
            GetScrollInfo(hwnd, SB_VERT, &si);
            int pos = g_scroll - MulDiv(delta, Scale(60), WHEEL_DELTA);
            int max_pos = std::max(si.nMin, si.nMax - static_cast<int>(si.nPage) + 1);
            if (pos > max_pos) pos = max_pos;
            if (pos < si.nMin) pos = si.nMin;
            if (pos != g_scroll) {
                g_scroll = pos;
                SetScrollPos(hwnd, SB_VERT, g_scroll, TRUE);
                ScrollCardsTo(g_scroll);
            }
            return 0;
        }

        case WM_COMMAND:
            HandleCommand(hwnd, LOWORD(wParam), HIWORD(wParam));
            return 0;

        case WM_APP_REFRESH:
            RefreshStatuses();
            SyncLogText();
            return 0;

        case WM_APP_DOWNLOAD_PROGRESS:
            if (g_btn_download && g_downloading.load()) {
                InvalidateRect(g_btn_download, nullptr, FALSE);
            }
            return 0;

        case WM_APP_DOWNLOAD_DONE: {
            g_downloading.store(false);
            g_download_percent.store(-1);
            if (g_btn_download) {
                EnableWindow(g_btn_download, TRUE);
                InvalidateRect(g_btn_download, nullptr, FALSE);
            }
            DownloadResult* res = reinterpret_cast<DownloadResult*>(lParam);
            if (res) {
                if (g_mgr) g_mgr->Logs().Append("下载", ToU8(res->message));
                MessageBoxW(hwnd, res->message.c_str(),
                            res->ok ? L"下载完成" : L"下载 p2ptun 失败",
                            MB_OK | (res->ok ? MB_ICONINFORMATION : MB_ICONWARNING));
                delete res;
            }
            return 0;
        }

        case WM_CLOSE: {
            if (g_mgr) {
                // 把编辑框里的内容落盘（不启动），再停掉所有隧道
                for (size_t i = 0; i < g_cards.size(); ++i) {
                    p2ptun::TunnelRule tmp;
                    std::string err;
                    ApplyCardToConfig(i, tmp, err);
                }
                g_mgr->StopAll(true);
            }
            DestroyWindow(hwnd);
            return 0;
        }

        case WM_DESTROY:
            g_stopping.store(true);
            g_card_canvas = nullptr;
            g_card_view = nullptr;
            g_hwnd = nullptr;
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ---------------------------------------------------------------------------
// 入口
// ---------------------------------------------------------------------------
int RunGuiMain(HINSTANCE hInstance, int nCmdShow) {
    HANDLE single_mutex = CreateMutexW(nullptr, TRUE, L"Global\\P2PTunManager_SingleInstance_Mutex");
    if (single_mutex && GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr, L"p2ptun 管理器已在运行中。", L"p2ptun", MB_OK | MB_ICONINFORMATION);
        ReleaseMutex(single_mutex);
        return 0;
    }

    SetProcessDPIAware();

    INITCOMMONCONTROLSEX icex{};
    icex.dwSize = sizeof(icex);
    icex.dwICC = ICC_STANDARD_CLASSES;
    InitCommonControlsEx(&icex);

    auto mgr = std::make_unique<p2ptun::MultiTunnelManager>(DefaultConfigFileNextToExe());
    g_mgr = mgr.get();
    // GUI 启动后初始状态一律停在停止：不自动拉起上次的隧道，并把 enabled 落盘为 false
    mgr->StopAll(true);

    const wchar_t* kClassName = L"P2PTunMinimalCardClass";
    WNDCLASSEXW wc{};
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = MainWndProc;
    wc.hInstance     = hInstance;
    wc.hIcon         = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kClassName;
    wc.hIconSm       = wc.hIcon;
    RegisterClassExW(&wc);

    const wchar_t* kCardViewClass = L"P2PTunCardViewClass";
    WNDCLASSEXW wcv{};
    wcv.cbSize        = sizeof(wcv);
    wcv.style         = CS_HREDRAW | CS_VREDRAW;
    wcv.lpfnWndProc   = CardViewProc;
    wcv.hInstance     = hInstance;
    wcv.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wcv.hbrBackground = nullptr;
    wcv.lpszClassName = kCardViewClass;
    RegisterClassExW(&wcv);

    const wchar_t* kCardCanvasClass = L"P2PTunCardCanvasClass";
    WNDCLASSEXW wcc{};
    wcc.cbSize        = sizeof(wcc);
    wcc.style         = CS_HREDRAW | CS_VREDRAW;
    wcc.lpfnWndProc   = CardCanvasProc;
    wcc.hInstance     = hInstance;
    wcc.hCursor       = LoadCursorW(nullptr, IDC_ARROW);
    wcc.hbrBackground = nullptr;
    wcc.lpszClassName = kCardCanvasClass;
    RegisterClassExW(&wcc);

    UpdateDpiFromWindow(GetDesktopWindow());
    HWND hwnd = CreateWindowExW(
        WS_EX_COMPOSITED, kClassName, L"p2ptun 穿透管理器",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN | WS_VSCROLL,
        CW_USEDEFAULT, CW_USEDEFAULT, Scale(600), Scale(620),
        nullptr, nullptr, hInstance, nullptr);
    if (!hwnd) return 1;

    std::atomic<bool>* stop_flag = &g_stopping;
    g_poll_thread = std::thread([hwnd, mgr_ptr = mgr.get(), stop_flag]() {
        while (!stop_flag->load()) {
            mgr_ptr->PollAllStatuses();
            if (!IsWindow(hwnd)) break;
            PostMessageW(hwnd, WM_APP_REFRESH, 0, 0);
            for (int i = 0; i < 8 && !stop_flag->load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
        }
    });

    ShowWindow(hwnd, nCmdShow);
    UpdateWindow(hwnd);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(hwnd, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    g_stopping.store(true);
    if (g_poll_thread.joinable()) g_poll_thread.join();
    mgr->StopAll(false);
    g_mgr = nullptr;

    DestroyUiResources();

    if (single_mutex) {
        ReleaseMutex(single_mutex);
        CloseHandle(single_mutex);
    }
    return static_cast<int>(msg.wParam);
}

} // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    return RunGuiMain(hInstance, nCmdShow);
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int nCmdShow) {
    return RunGuiMain(hInstance, nCmdShow);
}

int main() {
    return RunGuiMain(GetModuleHandleW(nullptr), SW_SHOWNORMAL);
}

#else
#include <iostream>
int main() {
    p2ptun::MultiTunnelManager mgr("config.json");
    std::cout << "p2ptun-manager core initialized (" << mgr.GetRowViews().size() << " rules).\n";
    return 0;
}
#endif
