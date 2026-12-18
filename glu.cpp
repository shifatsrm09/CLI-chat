/**
 * GLU Chat - Military-Grade Native Console Host with Fail-Safe Tray Integration
 * & Custom Card-Style Security PIN Lock Screen
 *
 * Enhanced High-Reliability Native Host:
 *  - Zero runtime dependencies (statically linked, payload embedded)
 *  - 100% Fail-Safe System Tray interception: 'X' button NEVER terminates prematurely
 *  - Security PIN Lock Screen: 4 sleek cards matching the exact design
 *  - Shows typed characters in real time inside the cards
 *  - Non-case-sensitive validation for "CFAT"
 *  - Background process protection: locking to tray NEVER terminates child process or drops transfers
 *  - Non-blocking SendMessageTimeoutW + Geometric Titlebar Fallback
 *  - Kernel-level SetConsoleCtrlHandler protection against OS-level termination
 *  - Hook health watchdog timer with automated recovery
 *  - Full ANSI console support, cursor control, and progress animations
 *  - Single-instance protection and restore signaling
 */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <commdlg.h>
#include <shlobj.h>
#include <string>
#include <vector>

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "gdi32.lib")

#define ID_TRAY_ICON       2001
#define ID_TRAY_RESTORE    2002
#define ID_TRAY_HIDE       2003
#define ID_TRAY_EXIT       2004
#define IDT_HOOK_WATCHDOG  5001
#define IDT_WRONG_FLASH    6001
#define IDT_TARGET_POSITION 6002

#define WM_APP_TRAY        (WM_APP + 1)
#define IDR_EMBEDDED_DEV   101

/* ─── Global State ───────────────────────────────────────────────────────── */
static HINSTANCE        g_hInstance         = NULL;
static HWND             g_hWndHost          = NULL; // Message-only window for Tray
static HWND             g_hConsole          = NULL; // Real Console Window
static HHOOK            g_hMouseHook        = NULL;
static HHOOK            g_hKbdHook          = NULL;
static NOTIFYICONDATAW  g_nid               = {0};
static bool             g_bTrayActive       = false;
static bool             g_bExiting          = false;
static bool             g_bCloseMouseDown   = false;
static HANDLE           g_hSingleMutex      = NULL;

static HANDLE           g_hChildProcess     = NULL;
static std::wstring g_engineCommand, g_engineDirectory, g_session;
static ULONGLONG g_startedAt = 0, g_restartAt = 0;
static DWORD g_restartDelay = 1000;
static HWND             g_hTargetBtnWnd     = NULL;
static HWINEVENTHOOK    g_hWinEventHook     = NULL;
static bool             g_bTargetBtnHover   = false;


/* ─── Security PIN State ─────────────────────────────────────────────────── */
static const wchar_t*   GLU_PIN_CODE        = L"CFAT";
static bool             g_bIsLocked         = true; // Starts in locked state
static HWND             g_hPinDialog        = NULL;
static bool             g_bPinSuccess       = false;
static wchar_t          g_szPinInput[8]     = {0};
static int              g_nPinLen           = 0;
static bool             g_bWrongFlash       = false;

/* ─── Forward Declarations ───────────────────────────────────────────────── */
LRESULT CALLBACK TrayHostWndProc(HWND, UINT, WPARAM, LPARAM);
LRESULT CALLBACK PinDialogWndProc(HWND, UINT, WPARAM, LPARAM);
LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam);
LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam);
BOOL WINAPI ConsoleCtrlHandler(DWORD dwCtrlType);
void CheckEngine();
bool PromptForPin(HWND hParent);
void ShowConsole(bool show);
void ShowTrayBalloon(const std::wstring& title, const std::wstring& msg);
void EnsureHooksInstalled();
void Cleanup();
bool FileExists(const std::wstring& path);
std::wstring ResolveOrExtractEngine(HINSTANCE hInstance, const std::wstring& appDir);
bool ExtractResourceToFile(HINSTANCE hInstance, int resId, const std::wstring& destPath);
bool IsPointInConsoleCloseButton(POINT pt);
LRESULT CALLBACK TargetBtnWndProc(HWND, UINT, WPARAM, LPARAM);
void CreateTargetButton(HINSTANCE hInstance);
void UpdateTargetButtonPosition();
void OpenSelectTargetDialog();

/* ─── Helper: File Existence Check ───────────────────────────────────────── */
bool FileExists(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY));
}

/* ─── Helper: Extract Resource to File ───────────────────────────────────── */
bool ExtractResourceToFile(HINSTANCE hInstance, int resId, const std::wstring& destPath) {
    HRSRC hRes = FindResourceW(hInstance, MAKEINTRESOURCEW(resId), RT_RCDATA);
    if (!hRes) return false;

    HGLOBAL hLoaded = LoadResource(hInstance, hRes);
    if (!hLoaded) return false;

    DWORD resSize = SizeofResource(hInstance, hRes);
    void* pData = LockResource(hLoaded);
    if (!pData || resSize == 0) return false;

    // Fast check: if existing file matches exact resource size, avoid re-writing
    HANDLE hExisting = CreateFileW(destPath.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (hExisting != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER fSize;
        if (GetFileSizeEx(hExisting, &fSize) && (DWORD)fSize.QuadPart == resSize) {
            CloseHandle(hExisting);
            return true;
        }
        CloseHandle(hExisting);
    }

    HANDLE hOut = CreateFileW(destPath.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hOut == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD written = 0;
    BOOL ok = WriteFile(hOut, pData, resSize, &written, NULL);
    CloseHandle(hOut);

    return (ok && written == resSize);
}

/* ─── Helper: Resolve Engine or Extract Embedded Payload ─────────────────── */
std::wstring ResolveOrExtractEngine(HINSTANCE hInstance, const std::wstring& appDir) {
    // 1. Companion dev.exe next to glu.exe
    if (FileExists(appDir + L"dev.exe")) {
        return L"\"" + appDir + L"dev.exe\"";
    }

    // 2. dev.exe in build/ folder
    if (FileExists(appDir + L"build\\dev.exe")) {
        return L"\"" + appDir + L"build\\dev.exe\"";
    }

    // 3. Extract embedded payload to %LOCALAPPDATA%\cli-chat\dev.exe
    wchar_t localApp[MAX_PATH] = {0};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localApp, MAX_PATH) > 0) {
        std::wstring cacheDir = std::wstring(localApp) + L"\\cli-chat";
        CreateDirectoryW(cacheDir.c_str(), NULL);
        std::wstring cachePath = cacheDir + L"\\dev.exe";
        if (ExtractResourceToFile(hInstance, IDR_EMBEDDED_DEV, cachePath)) {
            return L"\"" + cachePath + L"\"";
        }
    }

    // 4. Fallback extraction to %TEMP%\cli-chat\dev.exe
    wchar_t tempPath[MAX_PATH] = {0};
    if (GetTempPathW(MAX_PATH, tempPath) > 0) {
        std::wstring cacheDir = std::wstring(tempPath) + L"cli-chat";
        CreateDirectoryW(cacheDir.c_str(), NULL);
        std::wstring cachePath = cacheDir + L"\\dev.exe";
        if (ExtractResourceToFile(hInstance, IDR_EMBEDDED_DEV, cachePath)) {
            return L"\"" + cachePath + L"\"";
        }
    }

    // 5. Companion client-win.exe
    if (FileExists(appDir + L"client-win.exe")) {
        return L"\"" + appDir + L"client-win.exe\"";
    }

    // 6. Node.js developer fallback
    if (FileExists(appDir + L"dev.js")) {
        return L"node.exe \"" + appDir + L"dev.js\"";
    }
    if (FileExists(appDir + L"..\\dev.js")) {
        return L"node.exe \"" + appDir + L"..\\dev.js\"";
    }

    return L"";
}

static bool StartEngine() {
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> command(g_engineCommand.begin(), g_engineCommand.end());
    command.push_back(0);
    if (!CreateProcessW(NULL, command.data(), NULL, NULL, TRUE, 0, NULL,
                        g_engineDirectory.c_str(), &si, &pi)) return false;
    CloseHandle(pi.hThread);
    g_hChildProcess = pi.hProcess;
    g_startedAt = GetTickCount64();
    return true;
}

// Run on the host message thread so shutdown and restart cannot race.
void CheckEngine() {
    const ULONGLONG now = GetTickCount64();
    if (g_bExiting || g_engineCommand.empty()) return;
    if (g_hChildProcess) {
        if (WaitForSingleObject(g_hChildProcess, 0) != WAIT_OBJECT_0) return;
        DWORD code = 1;
        GetExitCodeProcess(g_hChildProcess, &code);
        CloseHandle(g_hChildProcess);
        g_hChildProcess = NULL;
        if (code == 0 || code == 0xC000013A) {
            g_bExiting = true;
            PostMessageW(g_hWndHost, WM_CLOSE, 0, 0);
            return;
        }
        if (now - g_startedAt > 60000) g_restartDelay = 1000;
    } else {
        if (now < g_restartAt || StartEngine()) return;
    }
    g_restartAt = now + g_restartDelay;
    if (g_restartDelay < 15000) g_restartDelay = g_restartDelay >= 8000 ? 15000 : g_restartDelay * 2;
}

/* ─── Console Control Handler (Kernel-Level Close Trap) ─────────────────── */
BOOL WINAPI ConsoleCtrlHandler(DWORD dwCtrlType) {
    if (dwCtrlType == CTRL_CLOSE_EVENT || dwCtrlType == CTRL_C_EVENT || dwCtrlType == CTRL_BREAK_EVENT) {
        if (!g_bExiting) {
            // Intercept close event: lock & hide console to tray instead of terminating
            ShowConsole(false);
            return TRUE; // Signal handled to prevent process termination
        }
    }
    return FALSE;
}

/* ─── Fail-Safe Hit-Testing for Close Button ('X') ───────────────────────── */
bool IsPointInConsoleCloseButton(POINT pt) {
    if (!g_hConsole || !IsWindow(g_hConsole) || !IsWindowVisible(g_hConsole)) return false;

    RECT rc;
    if (!GetWindowRect(g_hConsole, &rc)) return false;
    if (!PtInRect(&rc, pt)) return false;

    // Check 1: Non-blocking SendMessageTimeoutW (max 15ms to prevent hook timeouts)
    DWORD_PTR hitResult = 0;
    LRESULT lRes = SendMessageTimeoutW(
        g_hConsole,
        WM_NCHITTEST,
        0,
        MAKELPARAM(pt.x, pt.y),
        SMTO_ABORTIFHUNG | SMTO_NORMAL,
        15,
        &hitResult
    );
    if (lRes != 0 && hitResult == HTCLOSE) {
        return true;
    }

    // Check 2: Direct Geometric Fallback for Windows 10 & 11 Titlebar Close Box
    int captionHeight = GetSystemMetrics(SM_CYCAPTION) + GetSystemMetrics(SM_CYFRAME) + 4;
    int btnWidth = GetSystemMetrics(SM_CXSIZE) * 2;
    if (btnWidth < 46) btnWidth = 46;

    if (pt.y >= rc.top && pt.y <= (rc.top + captionHeight)) {
        if (pt.x >= (rc.right - btnWidth) && pt.x <= rc.right) {
            return true;
        }
    }

    return false;
}

/* ─── Ensure Hooks are Active ────────────────────────────────────────────── */
void EnsureHooksInstalled() {
    if (g_bExiting) return;

    if (!g_hMouseHook) {
        g_hMouseHook = SetWindowsHookExW(WH_MOUSE_LL, LowLevelMouseProc, GetModuleHandle(NULL), 0);
    }
    if (!g_hKbdHook) {
        g_hKbdHook = SetWindowsHookExW(WH_KEYBOARD_LL, LowLevelKeyboardProc, GetModuleHandle(NULL), 0);
    }
}

/* ─── Custom PIN Dialog Window Procedure (Card-Based Display) ────────────── */
LRESULT CALLBACK PinDialogWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            g_nPinLen = 0;
            g_szPinInput[0] = L'\0';
            g_bWrongFlash = false;

            // Enable Windows 10/11 Dark Mode on titlebar
            HMODULE hDwm = LoadLibraryW(L"dwmapi.dll");
            if (hDwm) {
                typedef HRESULT (WINAPI *DwmSetWindowAttributeProc)(HWND, DWORD, LPCVOID, DWORD);
                DwmSetWindowAttributeProc fn = (DwmSetWindowAttributeProc)GetProcAddress(hDwm, "DwmSetWindowAttribute");
                if (fn) {
                    BOOL bDark = TRUE;
                    fn(hWnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &bDark, sizeof(bDark));
                    fn(hWnd, 19, &bDark, sizeof(bDark));
                }
                FreeLibrary(hDwm);
            }
            return 0;
        }

        case WM_TIMER: {
            if (wParam == IDT_WRONG_FLASH) {
                KillTimer(hWnd, IDT_WRONG_FLASH);
                g_bWrongFlash = false;
                g_nPinLen = 0;
                g_szPinInput[0] = L'\0';
                InvalidateRect(hWnd, NULL, FALSE);
            }
            return 0;
        }

        case WM_CHAR: {
            if (g_bWrongFlash) return 0;

            wchar_t ch = (wchar_t)wParam;

            // Backspace deletes last character
            if (ch == VK_BACK) {
                if (g_nPinLen > 0) {
                    g_nPinLen--;
                    g_szPinInput[g_nPinLen] = L'\0';
                    InvalidateRect(hWnd, NULL, FALSE);
                }
                return 0;
            }

            // Escape cancels
            if (ch == VK_ESCAPE) {
                g_bPinSuccess = false;
                DestroyWindow(hWnd);
                return 0;
            }

            // Printable characters
            if (ch >= 32 && ch < 127) {
                if (g_nPinLen < 4) {
                    // Display uppercase as in the mockup
                    g_szPinInput[g_nPinLen++] = (wchar_t)towupper(ch);
                    g_szPinInput[g_nPinLen] = L'\0';
                    InvalidateRect(hWnd, NULL, FALSE);

                    // When 4 characters are entered, validate!
                    if (g_nPinLen == 4) {
                        if (_wcsicmp(g_szPinInput, GLU_PIN_CODE) == 0) {
                            g_bPinSuccess = true;
                            UpdateWindow(hWnd);
                            Sleep(80); // Brief visual confirmation
                            DestroyWindow(hWnd);
                        } else {
                            // Flash cards in warning red and clear
                            g_bWrongFlash = true;
                            InvalidateRect(hWnd, NULL, FALSE);
                            SetTimer(hWnd, IDT_WRONG_FLASH, 280, NULL);
                        }
                    }
                }
                return 0;
            }
            break;
        }

        case WM_KEYDOWN: {
            if (wParam == VK_BACK) {
                if (!g_bWrongFlash && g_nPinLen > 0) {
                    g_nPinLen--;
                    g_szPinInput[g_nPinLen] = L'\0';
                    InvalidateRect(hWnd, NULL, FALSE);
                }
                return 0;
            }
            if (wParam == VK_ESCAPE) {
                g_bPinSuccess = false;
                DestroyWindow(hWnd);
                return 0;
            }
            break;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hWnd, &ps);

            RECT clientRect;
            GetClientRect(hWnd, &clientRect);
            int W = clientRect.right - clientRect.left;
            int H = clientRect.bottom - clientRect.top;

            // Double Buffering for 100% flicker-free rendering
            HDC hdcMem = CreateCompatibleDC(hdc);
            HBITMAP hbmMem = CreateCompatibleBitmap(hdc, W, H);
            HBITMAP hbmOld = (HBITMAP)SelectObject(hdcMem, hbmMem);

            // 1. Fill Background: Exact #251B2D (RGB 37, 27, 45)
            HBRUSH hbrBg = CreateSolidBrush(RGB(37, 27, 45));
            FillRect(hdcMem, &clientRect, hbrBg);
            DeleteObject(hbrBg);

            // 2. Card Layout (Exact dimensions from mockup):
            // Width: 94px, Height: 132px, Spacing: 42px
            const int cardW = 94;
            const int cardH = 132;
            const int cardGap = 42;
            const int totalW = 4 * cardW + 3 * cardGap; // 502px
            const int startX = (W - totalW) / 2;
            const int startY = (H - cardH) / 2;

            // Card brushes: Normal (#333333 / RGB 51,51,51) vs Wrong PIN flash
            HBRUSH hbrCardNormal = CreateSolidBrush(RGB(51, 51, 51));
            HBRUSH hbrCardWrong  = CreateSolidBrush(RGB(110, 32, 42));
            HBRUSH hbrCard = g_bWrongFlash ? hbrCardWrong : hbrCardNormal;

            // Font for letters: Segoe UI, ~74px height, clean crisp bold
            HFONT hFontLetter = CreateFontW(
                74, 0, 0, 0, FW_REGULAR, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                DEFAULT_PITCH | FF_SWISS, L"Segoe UI"
            );
            HFONT hFontOld = (HFONT)SelectObject(hdcMem, hFontLetter);

            SetBkMode(hdcMem, TRANSPARENT);
            SetTextColor(hdcMem, RGB(255, 255, 255)); // Crisp White

            // Draw the 4 cards
            for (int i = 0; i < 4; ++i) {
                int cx = startX + i * (cardW + cardGap);
                RECT rcCard = { cx, startY, cx + cardW, startY + cardH };

                // Draw card rectangle
                FillRect(hdcMem, &rcCard, hbrCard);

                // Draw typed character centered in card
                if (i < g_nPinLen && !g_bWrongFlash) {
                    wchar_t ch = g_szPinInput[i];
                    DrawTextW(hdcMem, &ch, 1, &rcCard, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
                }
            }

            SelectObject(hdcMem, hFontOld);
            DeleteObject(hFontLetter);
            DeleteObject(hbrCardNormal);
            DeleteObject(hbrCardWrong);

            // Copy backbuffer to screen
            BitBlt(hdc, 0, 0, W, H, hdcMem, 0, 0, SRCCOPY);

            SelectObject(hdcMem, hbmOld);
            DeleteObject(hbmMem);
            DeleteDC(hdcMem);

            EndPaint(hWnd, &ps);
            return 0;
        }

        case WM_ERASEBKGND:
            return 1; // Handled in double-buffered WM_PAINT

        case WM_CLOSE: {
            g_bPinSuccess = false;
            DestroyWindow(hWnd);
            return 0;
        }
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

/* ─── Security PIN Prompt (Modal Window) ─────────────────────────────────── */
bool PromptForPin(HWND hParent) {
    if (g_hPinDialog && IsWindow(g_hPinDialog)) {
        ShowWindow(g_hPinDialog, SW_RESTORE);
        SetForegroundWindow(g_hPinDialog);
        return false;
    }

    g_bPinSuccess = false;

    static bool s_classRegistered = false;
    if (!s_classRegistered) {
        WNDCLASSEXW wcp = { sizeof(wcp) };
        wcp.lpfnWndProc   = PinDialogWndProc;
        wcp.hInstance     = g_hInstance;
        wcp.lpszClassName = L"GLUPinDialogClass";
        wcp.hIcon         = (HICON)LoadImageW(g_hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED);
        wcp.hIconSm       = (HICON)LoadImageW(g_hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, LR_SHARED);
        wcp.hCursor       = LoadCursorW(NULL, IDC_ARROW);
        wcp.hbrBackground = NULL;

        RegisterClassExW(&wcp);
        s_classRegistered = true;
    }

    // Sized to match the exact mockup proportions: ~760 x 400 client area
    RECT wr = { 0, 0, 760, 400 };
    DWORD dwStyle = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    AdjustWindowRectEx(&wr, dwStyle, FALSE, 0);

    int winW = wr.right - wr.left;
    int winH = wr.bottom - wr.top;
    int screenW = GetSystemMetrics(SM_CXSCREEN);
    int screenH = GetSystemMetrics(SM_CYSCREEN);
    int posX = (screenW - winW) / 2;
    int posY = (screenH - winH) / 2;

    HWND hDlg = CreateWindowExW(
        0,
        L"GLUPinDialogClass",
        L"\u2713 glu",
        dwStyle,
        posX, posY, winW, winH,
        NULL, NULL, g_hInstance, NULL
    );

    if (!hDlg) return false;

    g_hPinDialog = hDlg;

    HICON hIcon = (HICON)LoadImageW(g_hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, LR_SHARED);
    if (hIcon) {
        SendMessageW(hDlg, WM_SETICON, ICON_SMALL, (LPARAM)hIcon);
    }

    ShowWindow(hDlg, SW_SHOW);
    SetForegroundWindow(hDlg);

    // Modal message loop
    MSG msg;
    while (IsWindow(hDlg) && GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_hPinDialog = NULL;
    return g_bPinSuccess;
}

/* ─── Entry Point ────────────────────────────────────────────────────────── */
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int nCmdShow) {
    g_hInstance = hInstance;

    // 1. Single Instance Protection: restore existing session if already running
    g_hSingleMutex = CreateMutexW(NULL, FALSE, L"Local\\GLUChatSingleInstanceMutex");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND hWndExisting = FindWindowW(L"GLUChatTrayHostClass", L"GLUChatHost");
        if (!hWndExisting) {
            hWndExisting = FindWindowW(L"CLIChatTrayHostClass", L"CLIChatHost");
        }
        if (hWndExisting) {
            PostMessageW(hWndExisting, WM_APP_TRAY, 0, WM_LBUTTONDBLCLK);
        }
        if (g_hSingleMutex) CloseHandle(g_hSingleMutex);
        return 0;
    }

    // 2. Allocate dedicated native Windows Console
    AllocConsole();
    g_hConsole = GetConsoleWindow();

    // Immediately hide the console window until initial PIN is validated
    if (g_hConsole) {
        ShowWindow(g_hConsole, SW_HIDE);
    }

    // Install Kernel-Level Console Control Handler
    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);

    // Load custom app icon from resources
    HICON hAppIcon = (HICON)LoadImageW(hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED);
    if (!hAppIcon) {
        hAppIcon = LoadIconW(NULL, IDI_APPLICATION);
    }
    HICON hAppIconSmall = (HICON)LoadImageW(hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, LR_SHARED);
    if (!hAppIconSmall) {
        hAppIconSmall = hAppIcon;
    }

    if (g_hConsole) {
        SetConsoleTitleW(L"glu");
        SendMessageW(g_hConsole, WM_SETICON, ICON_BIG, (LPARAM)hAppIcon);
        SendMessageW(g_hConsole, WM_SETICON, ICON_SMALL, (LPARAM)hAppIconSmall);

        // Enable native ANSI escape codes and line editing in Windows Console
        HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
        if (hOut != INVALID_HANDLE_VALUE) {
            DWORD dwMode = 0;
            if (GetConsoleMode(hOut, &dwMode)) {
                dwMode |= ENABLE_VIRTUAL_TERMINAL_PROCESSING | ENABLE_PROCESSED_OUTPUT;
                SetConsoleMode(hOut, dwMode);
            }
        }

        HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
        if (hIn != INVALID_HANDLE_VALUE) {
            DWORD dwMode = 0;
            if (GetConsoleMode(hIn, &dwMode)) {
                dwMode |= ENABLE_VIRTUAL_TERMINAL_INPUT | ENABLE_PROCESSED_INPUT | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT;
                SetConsoleMode(hIn, dwMode);
            }
        }
    }

    // 3. Create hidden message-only window for Tray notifications & menu
    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc   = TrayHostWndProc;
    wc.hInstance     = hInstance;
    wc.lpszClassName = L"GLUChatTrayHostClass";
    wc.hIcon         = hAppIcon;
    wc.hIconSm       = hAppIconSmall;

    RegisterClassExW(&wc);

    g_hWndHost = CreateWindowExW(
        0,
        L"GLUChatTrayHostClass",
        L"GLUChatHost",
        0, 0, 0, 0, 0,
        HWND_MESSAGE, NULL, hInstance, NULL
    );

    // 4. Setup System Tray Icon
    memset(&g_nid, 0, sizeof(g_nid));
    g_nid.cbSize           = sizeof(g_nid);
    g_nid.hWnd             = g_hWndHost;
    g_nid.uID              = ID_TRAY_ICON;
    g_nid.uFlags           = NIF_ICON | NIF_MESSAGE | NIF_TIP;
    g_nid.uCallbackMessage = WM_APP_TRAY;
    g_nid.hIcon            = hAppIconSmall;
    wcscpy_s(g_nid.szTip, L"glu");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
    g_bTrayActive = true;

    // 5. Install Low-Level Mouse & Keyboard Hooks
    EnsureHooksInstalled();

    // 6. Hook Health Watchdog Timer (checks hook validity every 1000ms)
    SetTimer(g_hWndHost, IDT_HOOK_WATCHDOG, 200, NULL);
    CreateTargetButton(hInstance);

    // 7. Forward any CLI arguments passed to glu.exe
    std::wstring cmdArgs;
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (argv && argc > 1) {
        for (int i = 1; i < argc; ++i) {
            if (!cmdArgs.empty()) cmdArgs += L" ";
            cmdArgs += argv[i];
        }
        LocalFree(argv);
    }

    // Determine current executable directory
    wchar_t exePath[MAX_PATH] = {0};
    GetModuleFileNameW(NULL, exePath, MAX_PATH);
    std::wstring appDir = exePath;
    size_t lastSlash = appDir.find_last_of(L"\\/");
    if (lastSlash != std::wstring::npos) {
        appDir = appDir.substr(0, lastSlash + 1);
    } else {
        appDir = L".\\";
    }

    // Resolve or extract the chat engine
    std::wstring targetCmd = ResolveOrExtractEngine(hInstance, appDir);

    if (targetCmd.empty()) {
        MessageBoxW(NULL,
            L"Could not launch chat engine.\n\nPlease check your Windows temp or local app data permissions.",
            L"GLU - Error",
            MB_ICONERROR | MB_OK);
        Cleanup();
        return 1;
    }

    if (!cmdArgs.empty()) {
        targetCmd += L" " + cmdArgs;
    }

    GUID id = {};
    wchar_t sessionId[40] = {};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, sessionId, 40)) {
        Cleanup();
        return 1;
    }
    g_session = std::wstring(L"glu-") + sessionId;
    SetEnvironmentVariableW(L"GLU_SESSION", g_session.c_str());
    g_engineDirectory = appDir;
    g_engineCommand = targetCmd;
    if (!StartEngine()) {
        g_engineCommand.clear();
        MessageBoxW(NULL, L"Could not start the chat engine.", L"GLU", MB_ICONERROR);
        Cleanup();
        return 1;
    }

    // 10. Initial PIN Security Check: Requires "CFAT" before revealing interface
    if (!PromptForPin(NULL)) {
        // User cancelled initial PIN authentication -> clean exit
        Cleanup();
        return 0;
    }

    // PIN validated successfully -> show the interface!
    ShowConsole(true);

    // 11. Message Loop
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    Cleanup();
    return 0;
}

/* ─── Select Target File Dialog (Defaults to Downloads Folder) ──────────── */
void OpenSelectTargetDialog() {
    wchar_t szFile[MAX_PATH * 2] = {0};
    PWSTR pszDownloads = NULL;
    std::wstring initialDir;
    static const KNOWNFOLDERID kDownloadsId = {
        0x374DE290, 0x123F, 0x4565, { 0x91, 0x64, 0x39, 0xC4, 0x92, 0x5E, 0x46, 0x7B }
    };
    if (SUCCEEDED(SHGetKnownFolderPath(kDownloadsId, 0, NULL, &pszDownloads)) && pszDownloads) {
        initialDir = pszDownloads;
        CoTaskMemFree(pszDownloads);
    }

    OPENFILENAMEW ofn = {0};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hConsole;
    ofn.lpstrFilter = L"All Files (*.*)\0*.*\0";
    ofn.lpstrFile = szFile;
    ofn.nMaxFile = (DWORD)(sizeof(szFile) / sizeof(wchar_t));
    ofn.lpstrInitialDir = initialDir.empty() ? NULL : initialDir.c_str();
    ofn.lpstrTitle = L"Select Target";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

    if (GetOpenFileNameW(&ofn)) {
        const std::wstring pipe = L"\\\\.\\pipe\\" + g_session;
        HANDLE picker = CreateFileW(pipe.c_str(), GENERIC_WRITE, 0, NULL,
                                    OPEN_EXISTING, 0, NULL);
        const DWORD bytes = (DWORD)(wcslen(szFile) * sizeof(wchar_t));
        DWORD sent = 0;
        if (picker != INVALID_HANDLE_VALUE) {
            WriteFile(picker, szFile, bytes, &sent, NULL);
            CloseHandle(picker);
        }
        if (sent != bytes)
            MessageBoxW(g_hConsole, L"Chat is restarting. Please select the file again.",
                        L"Select Target", MB_OK | MB_ICONINFORMATION);
    }

    if (g_hConsole && IsWindow(g_hConsole)) {
        SetForegroundWindow(g_hConsole);
    }
}

/* ─── "Select Target" Floating Button Overlay for Console ────────────────── */
void UpdateTargetButtonPosition() {
    if (!g_hTargetBtnWnd || !IsWindow(g_hTargetBtnWnd)) return;

    if (g_bIsLocked || !g_hConsole || !IsWindow(g_hConsole) ||
        !IsWindowVisible(g_hConsole) || IsIconic(g_hConsole)) {
        ShowWindow(g_hTargetBtnWnd, SW_HIDE);
        return;
    }

    RECT rcClient = {0};
    if (!GetClientRect(g_hConsole, &rcClient)) return;
    POINT ptTopRight = { rcClient.right, rcClient.top };
    ClientToScreen(g_hConsole, &ptTopRight);
    const int btnW = 112;
    const int btnH = 28;
    const int marginX = 12;
    const int marginY = 8;

    SetWindowPos(
        g_hTargetBtnWnd,
        HWND_TOP,
        ptTopRight.x - btnW - marginX,
        ptTopRight.y + marginY,
        btnW,
        btnH,
        SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOSENDCHANGING
    );
}

LRESULT CALLBACK TargetBtnWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_TIMER:
            if (wParam == IDT_TARGET_POSITION) {
                UpdateTargetButtonPosition();
                return 0;
            }
            break;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hWnd, &ps);
            RECT rc;
            GetClientRect(hWnd, &rc);

            COLORREF bgCol = g_bTargetBtnHover ? RGB(72, 58, 86) : RGB(51, 51, 51);
            COLORREF borderCol = g_bTargetBtnHover ? RGB(140, 118, 165) : RGB(90, 90, 90);

            HBRUSH hBg = CreateSolidBrush(bgCol);
            FillRect(hdc, &rc, hBg);
            DeleteObject(hBg);

            HPEN hPen = CreatePen(PS_SOLID, 1, borderCol);
            HPEN hOldPen = (HPEN)SelectObject(hdc, hPen);
            HBRUSH hOldBrush = (HBRUSH)SelectObject(hdc, GetStockObject(NULL_BRUSH));
            Rectangle(hdc, rc.left, rc.top, rc.right, rc.bottom);
            SelectObject(hdc, hOldBrush);
            SelectObject(hdc, hOldPen);
            DeleteObject(hPen);

            HFONT hFont = CreateFontW(
                15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI"
            );
            HFONT hOldFont = (HFONT)SelectObject(hdc, hFont);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, RGB(255, 255, 255));
            DrawTextW(hdc, L"Select Target", -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            SelectObject(hdc, hOldFont);
            DeleteObject(hFont);

            EndPaint(hWnd, &ps);
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!g_bTargetBtnHover) {
                g_bTargetBtnHover = true;
                TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hWnd, 0 };
                TrackMouseEvent(&tme);
                InvalidateRect(hWnd, NULL, FALSE);
            }
            return 0;
        }
        case WM_MOUSELEAVE: {
            g_bTargetBtnHover = false;
            InvalidateRect(hWnd, NULL, FALSE);
            return 0;
        }
        case WM_LBUTTONUP: {
            OpenSelectTargetDialog();
            return 0;
        }
        case WM_SETCURSOR: {
            SetCursor(LoadCursorW(NULL, IDC_HAND));
            return TRUE;
        }
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

void CALLBACK ConsoleWinEventProc(
    HWINEVENTHOOK hWinEventHook,
    DWORD event,
    HWND hwnd,
    LONG idObject,
    LONG idChild,
    DWORD dwEventThread,
    DWORD dwmsEventTime
) {
    if (hwnd == g_hConsole && idObject == OBJID_WINDOW &&
        (event == EVENT_OBJECT_LOCATIONCHANGE ||
         event == EVENT_SYSTEM_MINIMIZESTART ||
         event == EVENT_SYSTEM_MINIMIZEEND ||
         event == EVENT_OBJECT_SHOW ||
         event == EVENT_OBJECT_HIDE)) {
        UpdateTargetButtonPosition();
    }
}

void CreateTargetButton(HINSTANCE hInstance) {
    WNDCLASSEXW wc = {0};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = TargetBtnWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"GluTargetBtnClass";
    RegisterClassExW(&wc);

    g_hTargetBtnWnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"GluTargetBtnClass",
        L"Select Target",
        WS_POPUP,
        0, 0, 112, 28,
        g_hConsole,
        NULL,
        hInstance,
        NULL
    );

    if (g_hConsole) {
        DWORD conPid = 0;
        GetWindowThreadProcessId(g_hConsole, &conPid);
        g_hWinEventHook = SetWinEventHook(
            EVENT_SYSTEM_MINIMIZESTART, EVENT_OBJECT_LOCATIONCHANGE,
            NULL, ConsoleWinEventProc, conPid, 0,
            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS
        );
        // Window-location events are asynchronous. Refresh on the button's
        // UI thread as well so the overlay stays attached while dragging.
        SetTimer(g_hTargetBtnWnd, IDT_TARGET_POSITION, 1, NULL);
    }
}

/* ─── Show / Hide Console (With Lock Tracking) ───────────────────────────── */
void ShowConsole(bool show) {
    if (!g_hConsole || !IsWindow(g_hConsole)) return;

    if (show) {
        g_bIsLocked = false;
        ShowWindow(g_hConsole, SW_RESTORE);
        SetForegroundWindow(g_hConsole);
        if (g_hTargetBtnWnd && IsWindow(g_hTargetBtnWnd)) {
            ShowWindow(g_hTargetBtnWnd, SW_SHOWNOACTIVATE);
        }
    } else {
        if (g_bIsLocked) {
            UpdateTargetButtonPosition();
            return;
        }
        g_bIsLocked = true;
        ShowWindow(g_hConsole, SW_HIDE);
        ShowTrayBalloon(L"glu", L"glu is locked in the background. Double-click tray icon to unlock.");
    }
    UpdateTargetButtonPosition();
}

/* ─── Low-Level Mouse Hook (Intercepts clicking 'X' on Console) ──────────── */
LRESULT CALLBACK LowLevelMouseProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION) {
        MSLLHOOKSTRUCT* pMouse = (MSLLHOOKSTRUCT*)lParam;

        if (wParam == WM_LBUTTONDOWN || wParam == WM_NCLBUTTONDOWN) {
            if (IsPointInConsoleCloseButton(pMouse->pt)) {
                g_bCloseMouseDown = true;
                ShowConsole(false); // Locks and hides to tray
                return 1;           // Drop mouse down so conhost never terminates!
            }
        } else if (wParam == WM_LBUTTONUP || wParam == WM_NCLBUTTONUP) {
            if (g_bCloseMouseDown || IsPointInConsoleCloseButton(pMouse->pt)) {
                g_bCloseMouseDown = false;
                ShowConsole(false); // Locks and hides to tray
                return 1;           // Drop mouse up
            }
        }
    }
    return CallNextHookEx(g_hMouseHook, nCode, wParam, lParam);
}

/* ─── Low-Level Keyboard Hook (Intercepts Alt+F4 on Console) ─────────────── */
LRESULT CALLBACK LowLevelKeyboardProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        KBDLLHOOKSTRUCT* pKbd = (KBDLLHOOKSTRUCT*)lParam;
        if (pKbd->vkCode == VK_F4 && (pKbd->flags & LLKHF_ALTDOWN)) {
            if (GetForegroundWindow() == g_hConsole) {
                ShowConsole(false); // Locks and hides to tray
                return 1;           // Drop Alt+F4
            }
        }
        // Intercept Alt+Space system menu shortcut
        if (pKbd->vkCode == VK_SPACE && (pKbd->flags & LLKHF_ALTDOWN)) {
            if (GetForegroundWindow() == g_hConsole) {
                ShowConsole(false); // Locks and hides to tray
                return 1;
            }
        }
    }
    return CallNextHookEx(g_hKbdHook, nCode, wParam, lParam);
}

/* ─── Tray Host Window Procedure ─────────────────────────────────────────── */
LRESULT CALLBACK TrayHostWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_TIMER: {
            if (wParam == IDT_HOOK_WATCHDOG && !g_bExiting) {
                CheckEngine();
                EnsureHooksInstalled();
                UpdateTargetButtonPosition();
            }
            return 0;
        }

        case WM_APP_TRAY: {
            if (lParam == WM_LBUTTONDBLCLK) {
                // If locked, prompt for PIN first!
                if (g_bIsLocked) {
                    if (PromptForPin(g_hWndHost)) {
                        ShowConsole(true);
                    }
                } else {
                    ShowConsole(true);
                }
            }
            else if (lParam == WM_RBUTTONUP) {
                POINT pt;
                GetCursorPos(&pt);
                HMENU hMenu = CreatePopupMenu();
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_RESTORE, g_bIsLocked ? L"Unlock Terminal..." : L"Show Terminal");
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_HIDE,    L"Lock to Tray");
                AppendMenuW(hMenu, MF_SEPARATOR, 0, NULL);
                AppendMenuW(hMenu, MF_STRING, ID_TRAY_EXIT,    L"Exit glu");

                SetForegroundWindow(hWnd);
                int cmd = TrackPopupMenu(hMenu, TPM_RETURNCMD | TPM_NONOTIFY, pt.x, pt.y, 0, hWnd, NULL);
                DestroyMenu(hMenu);

                if (cmd == ID_TRAY_RESTORE) {
                    if (g_bIsLocked) {
                        if (PromptForPin(g_hWndHost)) {
                            ShowConsole(true);
                        }
                    } else {
                        ShowConsole(true);
                    }
                } else if (cmd == ID_TRAY_HIDE) {
                    ShowConsole(false);
                } else if (cmd == ID_TRAY_EXIT) {
                    g_bExiting = true;
                    PostQuitMessage(0);
                }
            }
            return 0;
        }

        case WM_CLOSE: {
            g_bExiting = true;
            PostQuitMessage(0);
            return 0;
        }
    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}

/* ─── Tray Notification Balloon ──────────────────────────────────────────── */
void ShowTrayBalloon(const std::wstring& title, const std::wstring& msg) {
    if (!g_bTrayActive) return;

    g_nid.uFlags |= NIF_INFO;
    wcsncpy_s(g_nid.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(g_nid.szInfo, msg.c_str(), _TRUNCATE);
    g_nid.dwInfoFlags = NIIF_INFO;
    g_nid.uTimeout = 3000;

    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

/* ─── Cleanup ────────────────────────────────────────────────────────────── */
void Cleanup() {
    g_bExiting = true;

    if (g_hPinDialog && IsWindow(g_hPinDialog)) {
        DestroyWindow(g_hPinDialog);
        g_hPinDialog = NULL;
    }

    if (g_hWndHost) {
        KillTimer(g_hWndHost, IDT_HOOK_WATCHDOG);
    }

    if (g_hMouseHook) {
        UnhookWindowsHookEx(g_hMouseHook);
        g_hMouseHook = NULL;
    }

    if (g_hKbdHook) {
        UnhookWindowsHookEx(g_hKbdHook);
        g_hKbdHook = NULL;
    }
    if (g_hWinEventHook) {
        UnhookWinEvent(g_hWinEventHook);
        g_hWinEventHook = NULL;
    }

    if (g_bTrayActive) {
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        g_bTrayActive = false;
    }

    if (g_hChildProcess) {
        if (WaitForSingleObject(g_hChildProcess, 500) == WAIT_TIMEOUT) {
            TerminateProcess(g_hChildProcess, 0);
        }
        CloseHandle(g_hChildProcess);
        g_hChildProcess = NULL;
    }

    if (!g_session.empty()) {
        wchar_t temp[MAX_PATH + 1] = {};
        DWORD len = GetTempPathW(MAX_PATH, temp);
        if (len && len < MAX_PATH) {
            std::wstring state = std::wstring(temp) + g_session + L".json";
            DeleteFileW(state.c_str());
            DeleteFileW((state + L".tmp").c_str());
        }
    }

    if (g_hConsole) {
        FreeConsole();
        g_hConsole = NULL;
    }

    if (g_hSingleMutex) {
        CloseHandle(g_hSingleMutex);
        g_hSingleMutex = NULL;
    }
}
