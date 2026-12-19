// GLU native chat window, tray and PIN prompt.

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
#define IDT_ENGINE 5001
#define IDT_WRONG_FLASH 6001

#define WM_APP_TRAY        (WM_APP + 1)
#define IDR_EMBEDDED_DEV   101

/* ─── Global State ───────────────────────────────────────────────────────── */
static HINSTANCE        g_hInstance         = NULL;
static HWND             g_hWndHost          = NULL; // Message-only window for Tray
static HWND g_hConsole = NULL, g_edit = NULL, g_history = NULL;
static HANDLE g_input = NULL, g_output = NULL;
static HBRUSH g_background = NULL;
static HFONT g_font = NULL;
static NOTIFYICONDATAW  g_nid               = {0};
static bool             g_bTrayActive       = false;
static bool             g_bExiting          = false;

static HANDLE           g_hSingleMutex      = NULL;

static HANDLE           g_hChildProcess     = NULL;
static std::wstring g_engineCommand, g_engineDirectory, g_session;
static ULONGLONG g_startedAt = 0, g_restartAt = 0;
static DWORD g_restartDelay = 1000;
static HWND             g_hTargetBtnWnd     = NULL;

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
void CheckEngine();
bool PromptForPin(HWND hParent);
void ShowConsole(bool show);
void ShowTrayBalloon(const std::wstring& title, const std::wstring& msg);

void Cleanup();
bool FileExists(const std::wstring& path);
std::wstring ResolveOrExtractEngine(HINSTANCE hInstance, const std::wstring& appDir);
bool ExtractResourceToFile(HINSTANCE hInstance, int resId, const std::wstring& destPath);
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

static void CloseStreams() {
    if (g_input) CloseHandle(g_input);
    if (g_output) CloseHandle(g_output);
    g_input = g_output = NULL;
}

static bool StartEngine() {
    SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
    STARTUPINFOW si = { sizeof(si) };
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> command(g_engineCommand.begin(), g_engineCommand.end());
    command.push_back(0);
    si.dwFlags = STARTF_USESTDHANDLES;
    bool ready = CreatePipe(&si.hStdInput, &g_input, &sa, 65536) &&
                 CreatePipe(&g_output, &si.hStdOutput, &sa, 65536) &&
                 SetHandleInformation(g_input, HANDLE_FLAG_INHERIT, 0) &&
                 SetHandleInformation(g_output, HANDLE_FLAG_INHERIT, 0);
    si.hStdError = si.hStdOutput;
    bool started = ready && CreateProcessW(NULL, command.data(), NULL, NULL, TRUE,
        CREATE_NO_WINDOW, NULL, g_engineDirectory.c_str(), &si, &pi);
    if (si.hStdInput) CloseHandle(si.hStdInput);
    if (si.hStdOutput) CloseHandle(si.hStdOutput);
    if (!started) {
        CloseStreams();
        return false;
    }
    CloseHandle(pi.hThread);
    g_hChildProcess = pi.hProcess;
    g_startedAt = GetTickCount64();
    return true;
}

static void AppendChat(const std::wstring& text) {
    int length = GetWindowTextLengthW(g_history);
    if (length > 500000) {
        SendMessageW(g_history, EM_SETSEL, 0, 100000);
        SendMessageW(g_history, EM_REPLACESEL, FALSE, (LPARAM)L"");
    }
    SendMessageW(g_history, EM_SETSEL, -1, -1);
    SendMessageW(g_history, EM_SETSEL, GetWindowTextLengthW(g_history), -1);
    SendMessageW(g_history, EM_REPLACESEL, FALSE, (LPARAM)text.c_str());
    SendMessageW(g_history, EM_SCROLLCARET, 0, 0);
}

static void ReadEngine() {
    static std::string pending;
    if (!g_output) { pending.clear(); return; }
    char bytes[8192];
    DWORD available, count;
    for (int i = 0; i < 8 && PeekNamedPipe(g_output, NULL, 0, NULL, &available, NULL) && available; ++i) {
        if (!ReadFile(g_output, bytes, sizeof(bytes), &count, NULL) || !count) break;
        pending.append(bytes, count);
    }
    if (pending.empty()) return;
    // Retain a split UTF-8 character for the next read.
    size_t end = pending.size();
    size_t lead = end - 1;
    while (lead && (pending[lead] & 0xc0) == 0x80) --lead;
    unsigned char first = pending[lead];
    size_t width = first >= 240 ? 4 : first >= 224 ? 3 : first >= 192 ? 2 : 1;
    if (lead + width > end) end = lead;
    if (!end) return;
    std::wstring text(end, 0);
    text.resize(MultiByteToWideChar(CP_UTF8, 0, pending.data(), end, text.data(), end));
    pending.erase(0, end);
    std::wstring display;
    for (wchar_t ch : text) {
        if (ch == L'\n') display += L'\r';
        if (ch != L'\r') display += ch;
    }
    AppendChat(display);
}

static void DarkTitleBar(HWND window) {
    HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
    if (!dwm) return;
    using SetAttribute = HRESULT (WINAPI *)(HWND, DWORD, LPCVOID, DWORD);
    auto set = (SetAttribute)GetProcAddress(dwm, "DwmSetWindowAttribute");
    if (set) {
        BOOL dark = TRUE;
        if (FAILED(set(window, 20, &dark, sizeof(dark))))
            set(window, 19, &dark, sizeof(dark));
        COLORREF caption = RGB(22,25,28);
        set(window, 35, &caption, sizeof(caption)); // DWMWA_CAPTION_COLOR on Windows 11
    }
    FreeLibrary(dwm);
}

static LRESULT CALLBACK ChatProc(HWND window, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CLOSE:
            ShowConsole(false);
            return 0;
        case WM_SETFOCUS:
            SetFocus(g_edit);
            return 0;
        case WM_GETMINMAXINFO:
            ((MINMAXINFO*)lp)->ptMinTrackSize = {420, 260};
            return 0;
        case WM_SIZE: {
            if (wp == SIZE_MINIMIZED || !g_edit) return 0;
            int w = LOWORD(lp), h = HIWORD(lp);
            MoveWindow(g_history, 12, 12, w-24, h-68, TRUE);
            MoveWindow(g_edit, 20, h-37, w-168, 20, TRUE);
            MoveWindow(g_hTargetBtnWnd, w-130, h-42, 118, 30, TRUE);
            InvalidateRect(window, NULL, TRUE);
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(window, &ps);
            RECT area;
            GetClientRect(window, &area);
            RECT field = {12, area.bottom-42, area.right-140, area.bottom-12};
            HBRUSH brush = (HBRUSH)GetStockObject(DC_BRUSH);
            SetDCBrushColor(dc, RGB(32,36,41));
            FillRect(dc, &field, brush);
            SetDCBrushColor(dc, GetFocus() == g_edit ? RGB(94,132,132) : RGB(60,67,75));
            FrameRect(dc, &field, brush);
            EndPaint(window, &ps);
            return 0;
        }
        case WM_DRAWITEM: {
            auto item = (DRAWITEMSTRUCT*)lp;
            if (item->hwndItem != g_hTargetBtnWnd) break;
            HDC dc = item->hDC;
            int saved = SaveDC(dc);
            RECT box = item->rcItem;
            HBRUSH brush = (HBRUSH)GetStockObject(DC_BRUSH);
            SetDCBrushColor(dc, item->itemState & ODS_SELECTED ? RGB(35,45,50) : RGB(46,54,61));
            FillRect(dc, &box, brush);
            SetDCBrushColor(dc, item->itemState & ODS_FOCUS ? RGB(94,132,132) : RGB(68,79,87));
            FrameRect(dc, &box, brush);
            SelectObject(dc, (HFONT)SendMessageW(item->hwndItem, WM_GETFONT, 0, 0));
            SetBkMode(dc, TRANSPARENT);
            SetTextColor(dc, RGB(225,232,235));
            DrawTextW(dc, L"Select Target", -1, &box, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            RestoreDC(dc, saved);
            return TRUE;
        }
        case WM_COMMAND:
            if ((HWND)lp == g_edit && (HIWORD(wp) == EN_SETFOCUS || HIWORD(wp) == EN_KILLFOCUS))
                InvalidateRect(window, NULL, FALSE);
            if ((HWND)lp == g_hTargetBtnWnd && HIWORD(wp) == BN_CLICKED) {
                OpenSelectTargetDialog();
                SetFocus(g_edit);
                return 0;
            }
            break;
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORSTATIC:
            SetTextColor((HDC)wp, RGB(230,236,232));
            if ((HWND)lp == g_edit) {
                SetBkColor((HDC)wp, RGB(32,36,41));
                SetDCBrushColor((HDC)wp, RGB(32,36,41));
                return (LRESULT)GetStockObject(DC_BRUSH);
            }
            SetBkColor((HDC)wp, RGB(22,25,28));
            return (LRESULT)g_background;
    }
    return DefWindowProcW(window, msg, wp, lp);
}

static void SubmitLine() {
    wchar_t line[4097];
    int n = GetWindowTextW(g_edit, line, 4097);
    char data[16385];
    int bytes = WideCharToMultiByte(CP_UTF8, 0, line, n, data, sizeof(data)-1, NULL, NULL);
    data[bytes++] = '\n';
    DWORD written = 0;
    if (!g_input || !WriteFile(g_input, data, bytes, &written, NULL) || written != (DWORD)bytes) {
        AppendChat(L"\r\nEngine restarting. Try again shortly.\r\n");
        return;
    }
    AppendChat(std::wstring(L"> ") + line + L"\r\n");
    SetWindowTextW(g_edit, L"");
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
        CloseStreams();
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

/* ─── Custom PIN Dialog Window Procedure (Card-Based Display) ────────────── */
LRESULT CALLBACK PinDialogWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE: {
            g_nPinLen = 0;
            g_szPinInput[0] = L'\0';
            g_bWrongFlash = false;

            DarkTitleBar(hWnd);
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

    // Load custom app icon from resources
    HICON hAppIcon = (HICON)LoadImageW(hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 0, 0, LR_DEFAULTSIZE | LR_SHARED);
    if (!hAppIcon) {
        hAppIcon = LoadIconW(NULL, IDI_APPLICATION);
    }
    HICON hAppIconSmall = (HICON)LoadImageW(hInstance, MAKEINTRESOURCEW(1), IMAGE_ICON, 16, 16, LR_SHARED);
    if (!hAppIconSmall) {
        hAppIconSmall = hAppIcon;
    }

    g_background = CreateSolidBrush(RGB(22,25,28));
    WNDCLASSEXW chat = {sizeof(chat)};
    chat.hInstance = hInstance;
    chat.lpfnWndProc = ChatProc;
    chat.lpszClassName = L"GluChatWindow";
    chat.hIcon = hAppIcon;
    chat.hIconSm = hAppIconSmall;
    chat.hCursor = LoadCursorW(NULL, IDC_ARROW);
    chat.hbrBackground = g_background;
    RegisterClassExW(&chat);
    g_hConsole = CreateWindowW(chat.lpszClassName, L"glu", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 860, 540, NULL, NULL, hInstance, NULL);
    if (!g_hConsole) { Cleanup(); return 1; }
    DarkTitleBar(g_hConsole);
    DWORD child = WS_CHILD | WS_VISIBLE;
    g_history = CreateWindowW(L"EDIT", L"", child | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL,
        0,0,0,0, g_hConsole, NULL, hInstance, NULL);
    g_hTargetBtnWnd = CreateWindowW(L"BUTTON", L"Select Target", child | BS_OWNERDRAW,
        0,0,0,0, g_hConsole, NULL, hInstance, NULL);
    g_edit = CreateWindowExW(0, L"EDIT", L"", child | ES_AUTOHSCROLL,
        0,0,0,0, g_hConsole, NULL, hInstance, NULL);
    if (!g_edit || !g_history || !g_hTargetBtnWnd) { Cleanup(); return 1; }
    HMODULE themes = LoadLibraryW(L"uxtheme.dll");
    if (themes) {
        using SetTheme = HRESULT (WINAPI *)(HWND, LPCWSTR, LPCWSTR);
        auto setTheme = (SetTheme)GetProcAddress(themes, "SetWindowTheme");
        if (setTheme) setTheme(g_history, L"DarkMode_Explorer", NULL);
        FreeLibrary(themes);
    }
    g_font = CreateFontW(-16,0,0,0,FW_NORMAL,0,0,0,DEFAULT_CHARSET,0,0,CLEARTYPE_QUALITY,0,L"Consolas");
    SendMessageW(g_history, WM_SETFONT, (WPARAM)g_font, FALSE);
    SendMessageW(g_history, EM_SETLIMITTEXT, 1000000, 0);
    SendMessageW(g_edit, WM_SETFONT, (WPARAM)g_font, FALSE);
    SendMessageW(g_edit, EM_SETLIMITTEXT, 4096, 0);
    SendMessageW(g_hTargetBtnWnd, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), FALSE);
    RECT area;
    GetClientRect(g_hConsole, &area);
    SendMessageW(g_hConsole, WM_SIZE, SIZE_RESTORED, MAKELPARAM(area.right, area.bottom));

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
    g_bTrayActive = Shell_NotifyIconW(NIM_ADD, &g_nid) != FALSE;

    if (!g_hWndHost || !g_bTrayActive || !SetTimer(g_hWndHost, IDT_ENGINE, 50, NULL)) {
        Cleanup();
        return 1;
    }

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
    SetEnvironmentVariableW(L"GLU_NATIVE_WINDOW", L"1");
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
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (msg.hwnd == g_edit && msg.message == WM_KEYDOWN && msg.wParam == VK_RETURN) {
            SubmitLine();
            continue;
        }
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

void ShowConsole(bool show) {
    if (!g_hConsole || g_bExiting) return;
    g_bIsLocked = !show;
    if (show) {
        ShowWindow(g_hConsole, IsIconic(g_hConsole) ? SW_RESTORE : SW_SHOW);
        SetForegroundWindow(g_hConsole);
        SetFocus(g_edit);
    } else {
        ShowWindow(g_hConsole, SW_HIDE);
    }
}

/* ─── Tray Host Window Procedure ─────────────────────────────────────────── */
LRESULT CALLBACK TrayHostWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_TIMER: {
            if (wParam == IDT_ENGINE && !g_bExiting) {
                ReadEngine();
                CheckEngine();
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
        KillTimer(g_hWndHost, IDT_ENGINE);
    }
    CloseStreams();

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
        DestroyWindow(g_hConsole);
        g_hConsole = NULL;
    }
    if (g_font) DeleteObject(g_font);
    if (g_background) DeleteObject(g_background);

    if (g_hSingleMutex) {
        CloseHandle(g_hSingleMutex);
        g_hSingleMutex = NULL;
    }
}
