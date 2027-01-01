// How Windows asks the person: a dialog of its own that stays until it is answered, and a message by the clock for what
// needs no answer. A notification with a button would need an installed app with an identity of its own.
#include "win/win.h"
// clang-format off: win.h has to come before anything that includes <windows.h>
#include "server.h"
// clang-format on
#include <commctrl.h>
#include <shellapi.h>

#define COMPONENT "server::desktop"
#define APP L"Physical tools"

enum { NOT_NOW = 100, FIRST_ACTION = 101, MESSAGE_MS = 10000, TRAY_EVENT = WM_APP + 1 };

typedef HRESULT(WINAPI *TaskDialogFn)(const TASKDIALOGCONFIG *, int *, int *, BOOL *);

static wchar_t *wide(Arena *a, Str s) {
    // Text with a NUL byte would be shown cut short. Nothing is shown then, as with the other systems' programs.
    if (str_find_char(s, '\0') >= 0) return nullptr;
    return px_wide(str_c(a, s));
}

// ---- a question -----------------------------------------------------------------------------------------------------

static HRESULT CALLBACK on_dialog(HWND window, UINT event, WPARAM w, LPARAM l, LONG_PTR data) {
    (void)w, (void)l;
    if (event == TDN_CREATED) // in front of the other windows, without taking the keyboard from them
        SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    if (event == TDN_TIMER && cancel_fired((Cancel *)data))
        SendMessageW(window, TDM_CLICK_BUTTON, NOT_NOW, 0); // NOLINT
    return S_OK;
}

static Str question(Arena *a, const wchar_t *title, const wchar_t *body, const StrPair *actions, size_t count,
                    Cancel *cancel) {
    HMODULE controls = LoadLibraryExW(L"comctl32.dll", nullptr, 0);
    TaskDialogFn show = controls ? (TaskDialogFn)(void *)GetProcAddress(controls, "TaskDialogIndirect") : nullptr;
    if (!show) {
        log_warn("desktop notification failed: this Windows has no task dialogs");
        return STR_NONE;
    }
    TASKDIALOG_BUTTON *buttons = NEW_N(a, TASKDIALOG_BUTTON, count + 1);
    for (size_t i = 0; i < count; i++)
        buttons[i] = (TASKDIALOG_BUTTON){FIRST_ACTION + (int)i, wide(a, actions[i].value)};
    buttons[count] = (TASKDIALOG_BUTTON){NOT_NOW, L"Not now"};
    TASKDIALOGCONFIG config = {.cbSize = sizeof config,
                               .dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_CALLBACK_TIMER,
                               .pszWindowTitle = APP,
                               .pszMainIcon = TD_INFORMATION_ICON,
                               .pszMainInstruction = title,
                               .pszContent = body,
                               .cButtons = (UINT)count + 1,
                               .pButtons = buttons,
                               // Enter, Escape and closing the window all mean the same: nothing is started.
                               .nDefaultButton = NOT_NOW,
                               .pfCallback = on_dialog,
                               .lpCallbackData = (LONG_PTR)cancel};
    int pressed = 0;
    HRESULT result = show(&config, &pressed, nullptr, nullptr);
    for (size_t i = 0; i < count; i++) free((void *)buttons[i].pszButtonText);
    if (FAILED(result)) {
        log_warn("desktop notification failed: error 0x%08lx", (unsigned long)result);
        return STR_NONE;
    }
    size_t i = (size_t)(pressed - FIRST_ACTION);
    return pressed >= FIRST_ACTION && i < count ? str_dup(a, actions[i].key) : STR_NONE;
}

// ---- a message ------------------------------------------------------------------------------------------------------

static LRESULT CALLBACK on_message(HWND window, UINT event, WPARAM w, LPARAM l) {
    if (event == TRAY_EVENT && (LOWORD(l) == NIN_BALLOONTIMEOUT || LOWORD(l) == NIN_BALLOONUSERCLICK))
        PostQuitMessage(0);
    return DefWindowProcW(window, event, w, l);
}

static void message(const wchar_t *title, const wchar_t *body, Cancel *cancel) {
    WNDCLASSW type = {.lpfnWndProc = on_message, .hInstance = GetModuleHandleW(nullptr), .lpszClassName = APP};
    RegisterClassW(&type); // a second time it only says that the class is there
    HWND window = CreateWindowExW(0, APP, APP, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, type.hInstance, nullptr);
    if (!window) {
        log_warn("desktop notification failed: error %lu", GetLastError());
        return;
    }
    NOTIFYICONDATAW icon = {.cbSize = sizeof icon,
                            .hWnd = window,
                            .uID = 1,
                            .uFlags = NIF_ICON | NIF_TIP | NIF_INFO | NIF_MESSAGE,
                            .uCallbackMessage = TRAY_EVENT,
                            .hIcon = LoadIconW(nullptr, MAKEINTRESOURCEW(32516)), // IDI_INFORMATION
                            .dwInfoFlags = NIIF_INFO};
    lstrcpynW(icon.szTip, APP, COUNT_OF(icon.szTip));
    lstrcpynW(icon.szInfoTitle, title, COUNT_OF(icon.szInfoTitle)); // these cut what is too long
    lstrcpynW(icon.szInfo, *body ? body : L" ", COUNT_OF(icon.szInfo));
    if (Shell_NotifyIconW(NIM_ADD, &icon)) {
        // The message goes when its icon goes, so the icon stays as long as it takes to read.
        int64_t until = mono_ms() + MESSAGE_MS;
        for (bool shown = true; shown && mono_ms() < until && !cancel_fired(cancel);) {
            MsgWaitForMultipleObjects(0, nullptr, FALSE, 100, QS_ALLINPUT);
            for (MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE); DispatchMessageW(&m))
                shown = shown && m.message != WM_QUIT;
        }
        Shell_NotifyIconW(NIM_DELETE, &icon);
    } else {
        log_warn("desktop notification failed: the taskbar did not take it");
    }
    DestroyWindow(window);
}

static Str windows_ask(void *ctx, Arena *a, Str title, Str body, const StrPair *actions, size_t count, Cancel *cancel) {
    (void)ctx;
    wchar_t *t = wide(a, title), *b = wide(a, body);
    Str answer = STR_NONE;
    if (!t || !b)
        log_warn("desktop notification failed: its text cannot be shown");
    else if (count)
        answer = question(a, t, b, actions, count, cancel);
    else
        message(t, b, cancel);
    free(t);
    free(b);
    return answer;
}

Desktop desktop_system(void) { return (Desktop){.ask = windows_ask}; }
