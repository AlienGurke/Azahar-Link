// Full screen without G-Sync / FreeSync (Windows), see link_fullscreen.h
// GPL-3.0-or-later.
#include "citra_qt/link/link_fullscreen.h"

#include <QWidget>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <QAbstractNativeEventFilter>
#include <QCoreApplication>
#include <set>
#endif

namespace Link
{
namespace Fullscreen
{
#ifdef _WIN32
namespace
{
std::set<HWND> windows;   // with the border now (UI thread only)

// the border: painted black here - Windows would draw it in the window frame's color (white)
class BorderFilter : public QAbstractNativeEventFilter
{
public:
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    bool nativeEventFilter(const QByteArray&, void* message, qintptr* result) override
#else
    bool nativeEventFilter(const QByteArray&, void* message, long* result) override
#endif
    {
        MSG* msg = static_cast<MSG*>(message);
        if (!msg || windows.empty() || (msg->message != WM_NCPAINT && msg->message != WM_NCACTIVATE) ||
            !windows.count(msg->hwnd))
            return false;
        if (msg->message == WM_NCPAINT)
        {
            if (HDC dc = GetWindowDC(msg->hwnd))
            {
                RECT r;
                GetWindowRect(msg->hwnd, &r);
                OffsetRect(&r, -r.left, -r.top);
                FrameRect(dc, &r, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
                ReleaseDC(msg->hwnd, dc);
            }
            if (result) *result = 0;
            return true;
        }
        // (-1: the active state changes without the frame being painted again)
        const LRESULT r = DefWindowProcW(msg->hwnd, WM_NCACTIVATE, msg->wParam, -1);
        if (result) *result = r;
        return true;
    }
};

void setBorder(HWND hwnd, bool on)
{
    // Windows 11 would round the corners and color the border (Windows 10 knows neither)
    typedef HRESULT(WINAPI * SetAttr)(HWND, DWORD, LPCVOID, DWORD);
    static SetAttr setAttr = []
    {
        HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
        return dwm ? (SetAttr)(void*)GetProcAddress(dwm, "DwmSetWindowAttribute") : (SetAttr) nullptr;
    }();
    if (setAttr)
    {
        // DWMWA_WINDOW_CORNER_PREFERENCE 33: 1 = not rounded, 0 = default
        const DWORD corner = on ? 1 : 0;
        setAttr(hwnd, 33, &corner, sizeof(corner));
        // DWMWA_BORDER_COLOR 34: 0xFFFFFFFE = none, 0xFFFFFFFF = default
        const DWORD color = on ? 0xFFFFFFFEu : 0xFFFFFFFFu;
        if (FAILED(setAttr(hwnd, 34, &color, sizeof(color))) && on)
        {
            const DWORD black = 0;
            setAttr(hwnd, 34, &black, sizeof(black));
        }
    }
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    SetWindowLongPtrW(hwnd, GWL_STYLE, on ? (style | WS_BORDER) : (style & ~(LONG_PTR)WS_BORDER));
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
}
}

void KeepComposed(QWidget* window)
{
    static BorderFilter* filter = nullptr;
    if (!filter)
    {
        filter = new BorderFilter;   // (stays to the end of the program)
        QCoreApplication::instance()->installNativeEventFilter(filter);
    }
    HWND hwnd = reinterpret_cast<HWND>(window->winId());
    windows.insert(hwnd);
    setBorder(hwnd, true);
}

void Leave(QWidget* window)
{
    HWND hwnd = reinterpret_cast<HWND>(window->winId());
    if (windows.erase(hwnd)) setBorder(hwnd, false);
}
#else
void KeepComposed(QWidget*) {}
void Leave(QWidget*) {}
#endif
}
}
