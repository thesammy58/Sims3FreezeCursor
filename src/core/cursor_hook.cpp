#include "cursor_hook.h"
#include "freeze_watchdog.h"
#include "../util/logger.h"
#include <Windows.h>

namespace S3FC {

namespace {

// WINDOW DISCOVERY - finds this process's own top-level, visible, unowned
// window. EnumWindows enumerates in Z-order (topmost first); a Sims 3
// process only ever has one such window, so the first match is it. See
// cursor_hook.h for why this doesn't go through D3D9 like S3MM's own copy
// of this feature does.
struct FindContext {
    DWORD pid = 0;
    HWND result = nullptr;
};

BOOL CALLBACK EnumWindowsProc(HWND hwnd, LPARAM lParam) {
    FindContext* ctx = reinterpret_cast<FindContext*>(lParam);

    DWORD windowPid = 0;
    GetWindowThreadProcessId(hwnd, &windowPid);
    if (windowPid != ctx->pid) return TRUE; // not ours - keep enumerating

    if (!IsWindowVisible(hwnd)) return TRUE;
    if (GetWindow(hwnd, GW_OWNER) != nullptr) return TRUE; // skip owned windows (dialogs, tooltips)

    ctx->result = hwnd;
    return FALSE; // found it - stop enumerating
}

HWND FindGameWindow() {
    FindContext ctx;
    ctx.pid = GetCurrentProcessId();
    EnumWindows(EnumWindowsProc, reinterpret_cast<LPARAM>(&ctx));
    return ctx.result;
}

// BUSY CURSOR - TS3.exe's own embedded busy-cursor asset: RT_ANICURSOR
// resource 103, a blue rotating spinner, confirmed by direct PE resource
// extraction/visual inspection to be one of the game's own cursors.
// Loaded straight from the running game process's
// own module via GetModuleHandle(nullptr) - since this mod's DLL is
// injected into the same process as TS3.exe, this has no Mono/icall
// dependency at all.
HCURSOR GetBusyCursor() {
    static HCURSOR s_busyCursor = nullptr;
    static bool s_loadAttempted = false;
    if (!s_loadAttempted) {
        s_loadAttempted = true;
        s_busyCursor = LoadCursor(GetModuleHandle(nullptr), MAKEINTRESOURCE(103));
        if (s_busyCursor) {
            LOG_INFO("[CursorHook] Loaded busy cursor (game executable resource 103)");
        } else {
            LOG_WARN("[CursorHook] Busy cursor (resource 103) failed to load, error " + ToHex(GetLastError()) + " - stalls will show no cursor change.");
        }
    }
    return s_busyCursor;
}

// Is the spinner what's actually on screen right now? GetCursor() can't
// answer that: it reports what THIS thread last asked for, which stays the
// spinner even after the pointer has visited another window and come back
// wearing that window's arrow. GetCursorInfo() reports the cursor really
// being drawn, whoever set it. For an animated cursor it returns the handle
// passed to SetCursor, not the current frame's, so a plain compare works.
bool BusyCursorOnScreen(HCURSOR busyCursor) {
    CURSORINFO ci = {};
    ci.cbSize = sizeof(ci);
    if (!GetCursorInfo(&ci)) {
        return true; // can't tell - leave it alone rather than restart the animation
    }
    return ci.hCursor == busyCursor;
}

} // namespace

volatile LONG CursorHook::s_setCursorMessages = 0;
volatile LONG CursorHook::s_cursorSwaps = 0;

long CursorHook::SetCursorMessages() { return InterlockedCompareExchange(&s_setCursorMessages, 0, 0); }
long CursorHook::CursorSwaps() { return InterlockedCompareExchange(&s_cursorSwaps, 0, 0); }

CursorHook& CursorHook::Get() {
    static CursorHook instance;
    return instance;
}

bool CursorHook::Initialize() {
    if (m_installed) return true;

    m_hwnd = FindGameWindow();
    if (!m_hwnd) return false; // window doesn't exist yet - caller retries

    m_originalWndProc = (WNDPROC)SetWindowLongPtr(m_hwnd, GWLP_WNDPROC, (LONG_PTR)HookedWndProc);
    if (!m_originalWndProc) {
        LOG_ERROR("[CursorHook] SetWindowLongPtr failed, GetLastError=" + std::to_string(GetLastError()));
        m_hwnd = nullptr;
        return false;
    }

    m_installed = true;
    LOG_INFO("[CursorHook] Subclassed game window " + ToHex((uintptr_t)m_hwnd));
    return true;
}

void CursorHook::NudgeCursor() {
    if (!m_installed || !m_hwnd) { return; }

    // Posted rather than sent. SendMessage would block this watchdog thread
    // until the game's UI thread got round to it, and the whole premise of
    // this mod is that the game is in the middle of not getting round to
    // things. Posting also means SetCursor still runs on the thread that owns
    // the window, which is the only thread allowed to do it.
    PostMessage(m_hwnd, WM_SETCURSOR, reinterpret_cast<WPARAM>(m_hwnd), MAKELPARAM(HTCLIENT, WM_MOUSEMOVE));
}

LRESULT CALLBACK CursorHook::HookedWndProc(HWND hWnd, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    // Whether we put the spinner up for the current stall, and so owe the
    // game its cursor back when the stall ends.
    static bool s_holdingBusyCursor = false;
    // The cursor the game itself last chose before we covered it - possibly
    // none at all, which is how the game hides the pointer in Tab camera view.
    static HCURSOR s_gameCursor = nullptr;

    if (uMsg == WM_SETCURSOR) {
        InterlockedIncrement(&s_setCursorMessages);
        const bool stalled = (FreezeWatchdog::Get().GetState() == WatchdogState::Stalled);
        // If resource 103 failed to load this is null, and we deliberately do
        // NOT fall back to a generic Windows cursor (IDC_WAIT and friends):
        // players should never see a plain Windows cursor for a sim stall.
        const HCURSOR busyCursor = GetBusyCursor();

        if (!stalled || !busyCursor) {
            const LRESULT gameResult = CallWindowProc(Get().m_originalWndProc, hWnd, uMsg, wParam, lParam);
            if (s_holdingBusyCursor) {
                // The stall just ended (the watchdog posts a WM_SETCURSOR on
                // every transition, so this runs even with the mouse still).
                // If the game just picked a cursor, that's the right one. If
                // it left the spinner in place, put back what it had before -
                // in Tab view that is no cursor, so the pointer vanishes again.
                s_holdingBusyCursor = false;
                if (busyCursor && GetCursor() == busyCursor) {
                    SetCursor(s_gameCursor);
                }
            }
            return gameResult;
        }

        // Spinner already showing: claim the message and do nothing else.
        // SetCursor restarts an .ani from frame 0 even with the same handle,
        // so calling it on every mouse move makes the spinner stutter. And
        // returning TRUE keeps the game from painting its own cursor over it.
        if (s_holdingBusyCursor && BusyCursorOnScreen(busyCursor)) {
            return TRUE;
        }

        // Either the stall has just started, or something replaced the
        // spinner since we set it - the pointer visited another window
        // (borderless + alt-tab) and came back with that window's arrow, or
        // the game set a cursor of its own. Note what the game last chose so
        // it can be handed back, then show the spinner over it. That includes
        // a hidden cursor: in Tab view a freeze is just as confusing, and the
        // spinner is the only sign of it.
        const HCURSOR current = GetCursor();
        if (current != busyCursor) {
            s_gameCursor = current;
        }
        SetCursor(busyCursor);
        InterlockedIncrement(&s_cursorSwaps);
        s_holdingBusyCursor = true;
        return TRUE;
    }

    // Focus coming back mid-stall. The game's own activation handling may set
    // its cursor, so rather than set ours first and have it overwritten, post
    // a WM_SETCURSOR that runs after the game is done and lets the check
    // above decide.
    if ((uMsg == WM_ACTIVATE && LOWORD(wParam) != WA_INACTIVE) ||
        (uMsg == WM_ACTIVATEAPP && wParam != FALSE)) {
        if (FreezeWatchdog::Get().GetState() == WatchdogState::Stalled) {
            Get().NudgeCursor();
        }
    }

    return CallWindowProc(Get().m_originalWndProc, hWnd, uMsg, wParam, lParam);
}
} // namespace S3FC
