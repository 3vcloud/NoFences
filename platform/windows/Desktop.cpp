// Windows: the pointer, the work area, the error dialog, the desktop folder, Steam, icons and the single-instance mutex.

#define NOMINMAX
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#include <shellapi.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "Entries.h"
#include "Platform.h"
#include "WebViewWindow.h"

namespace {

constexpr int kIconSize = 32;

std::wstring toWide(const std::string& text) {
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    std::wstring wide(length > 0 ? length : 1, L'\0');
    if (length > 0) {
        MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, wide.data(), length);
    }
    return wide;
}

// GDI+ is started the first time an icon is wanted, and stays on until the program exits.
bool gdiPlusReady() {
    static const bool started = [] {
        Gdiplus::GdiplusStartupInput input;
        ULONG_PTR token = 0;
        return Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok;
    }();
    return started;
}

std::optional<CLSID> pngEncoder() {
    UINT count = 0;
    UINT size = 0;
    Gdiplus::GetImageEncodersSize(&count, &size);
    std::vector<unsigned char> buffer(size);
    auto* encoders = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buffer.data());
    Gdiplus::GetImageEncoders(count, size, encoders);
    for (UINT i = 0; i < count; ++i) {
        if (std::wcscmp(encoders[i].MimeType, L"image/png") == 0) {
            return encoders[i].Clsid;
        }
    }
    return std::nullopt;
}

// The image as PNG bytes. The stream's length is the bytes written, since its memory block can be larger.
std::optional<std::vector<unsigned char>> savePng(Gdiplus::Image& image) {
    const auto encoder = pngEncoder();
    IStream* stream = nullptr;
    if (!encoder || FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) {
        return std::nullopt;
    }
    std::optional<std::vector<unsigned char>> png;
    if (image.Save(stream, &*encoder, nullptr) == Gdiplus::Ok) {
        ULARGE_INTEGER length{};
        LARGE_INTEGER origin{};
        HGLOBAL memory = nullptr;
        if (SUCCEEDED(stream->Seek(origin, STREAM_SEEK_END, &length)) && SUCCEEDED(GetHGlobalFromStream(stream, &memory))) {
            const auto* bytes = static_cast<const unsigned char*>(GlobalLock(memory));
            if (bytes) {
                png = std::vector<unsigned char>(bytes, bytes + length.QuadPart);
                GlobalUnlock(memory);
            }
        }
    }
    stream->Release();
    return png;
}

}  // namespace


void showError(const std::string& message) {
    std::fprintf(stderr, "%s\n", message.c_str());
    MessageBoxW(nullptr, toWide(message).c_str(), L"NoFences", MB_OK | MB_ICONERROR);
}

namespace nofences {

std::filesystem::path defaultDataDirectory() {
    const wchar_t* local = _wgetenv(L"LOCALAPPDATA");
    return std::filesystem::path(local ? local : L".") / L"NoFences";
}

std::filesystem::path desktopDirectory() {
    wchar_t path[MAX_PATH];
    if (SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, SHGFP_TYPE_CURRENT, path) == S_OK) {
        return path;
    }
    const wchar_t* profile = _wgetenv(L"USERPROFILE");
    return profile ? std::filesystem::path(profile) : std::filesystem::path(".");
}

void openTarget(const std::string& target) {
    // A link has no folder to start in, so the program is started with none.
    const std::wstring wideTarget = toWide(target);
    const std::wstring folder = isLink(target) ? std::wstring() : pathFromUtf8(target).parent_path().wstring();
    const auto result = reinterpret_cast<INT_PTR>(
        ShellExecuteW(nullptr, L"open", wideTarget.c_str(), nullptr, folder.empty() ? nullptr : folder.c_str(), SW_SHOWNORMAL));
    if (result > 32) {
        return;
    }
    // ShellExecute's codes at or below 32 are failures; the ones NoFences can meet get a plain reason.
    std::string reason;
    switch (result) {
        case SE_ERR_NOASSOC:
            reason = "no program is set up to open it";
            break;
        case SE_ERR_FNF:
        case SE_ERR_PNF:
            reason = "it couldn't be found";
            break;
        case SE_ERR_ACCESSDENIED:
            reason = "access was denied";
            break;
        default:
            reason = "Windows reported error " + std::to_string(result);
    }
    throw std::runtime_error("NoFences couldn't open " + target + ": " + reason + ".");
}

namespace {

// The shell's menu takes the command ids from kShellFirstId to kShellLastId; the extra items come after them.
constexpr UINT kShellFirstId = 1;
constexpr UINT kShellLastId = 0x7FFF;
constexpr UINT kExtraFirstId = 0x8000;

template <typename T>
void release(T* object) {
    if (object) {
        object->Release();
    }
}

template <typename T>
using ComPtr = std::unique_ptr<T, void (*)(T*)>;

// The shell's submenus and owner-drawn items are drawn by the menu's handlers, which get their messages through the window that
// owns the menu. While a menu is open, the foreground window passes those messages on to them.
IContextMenu2* menuHandler2 = nullptr;
IContextMenu3* menuHandler3 = nullptr;
WNDPROC ownerProc = nullptr;

LRESULT CALLBACK menuOwnerProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITMENUPOPUP || message == WM_MEASUREITEM || message == WM_DRAWITEM || message == WM_MENUCHAR) {
        LRESULT result = 0;
        if (menuHandler3 && SUCCEEDED(menuHandler3->HandleMenuMsg2(message, wParam, lParam, &result))) {
            return result;
        }
        if (menuHandler2 && message != WM_MENUCHAR && SUCCEEDED(menuHandler2->HandleMenuMsg(message, wParam, lParam))) {
            return 0;
        }
    }
    return CallWindowProcW(ownerProc, window, message, wParam, lParam);
}

// Puts the owner's window procedure back, and forgets the handlers, when the menu is done.
class MenuOwnerScope {
public:
    MenuOwnerScope(HWND window, WNDPROC previous) : window_(window) {
        ownerProc = previous;
    }
    ~MenuOwnerScope() {
        SetWindowLongPtrW(window_, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(ownerProc));
        menuHandler2 = nullptr;
        menuHandler3 = nullptr;
        ownerProc = nullptr;
    }
    MenuOwnerScope(const MenuOwnerScope&) = delete;
    MenuOwnerScope& operator=(const MenuOwnerScope&) = delete;

private:
    HWND window_;
};

std::string hresultText(HRESULT result) {
    char text[16];
    std::snprintf(text, sizeof(text), "0x%08lX", static_cast<unsigned long>(result));
    return text;
}

}  // namespace

bool shellMenuAvailable() {
    return true;
}

std::optional<std::size_t> showShellMenu(const std::string& target, const std::vector<std::string>& extraItems) {
    const std::wstring wideTarget = toWide(target);
    PIDLIST_ABSOLUTE rawItem = nullptr;
    HRESULT result = SHParseDisplayName(wideTarget.c_str(), nullptr, &rawItem, 0, nullptr);
    if (FAILED(result)) {
        throw std::runtime_error("NoFences couldn't show the menu for " + target + ": Windows reported " + hresultText(result) + ".");
    }
    std::unique_ptr<ITEMIDLIST, decltype(&CoTaskMemFree)> item(rawItem, CoTaskMemFree);

    // The item's folder and its place in it, which is how the shell asks for the item's own menu.
    IShellFolder* rawFolder = nullptr;
    PCUITEMID_CHILD child = nullptr;
    result = SHBindToParent(item.get(), IID_PPV_ARGS(&rawFolder), &child);
    if (FAILED(result)) {
        throw std::runtime_error("NoFences couldn't show the menu for " + target + ": Windows reported " + hresultText(result) + ".");
    }
    ComPtr<IShellFolder> folder(rawFolder, release<IShellFolder>);

    // The menu is owned by the window in front, which the user has just clicked. It has to be one of NoFences's own windows, since
    // its messages are passed on to the shell's handlers.
    const HWND owner = GetForegroundWindow();
    DWORD ownerProcess = 0;
    GetWindowThreadProcessId(owner, &ownerProcess);
    if (!owner || ownerProcess != GetCurrentProcessId()) {
        throw std::runtime_error("NoFences couldn't show the menu for " + target + ": none of its windows is in front.");
    }

    IContextMenu* rawMenu = nullptr;
    result = folder->GetUIObjectOf(owner, 1, &child, IID_IContextMenu, nullptr, reinterpret_cast<void**>(&rawMenu));
    if (FAILED(result)) {
        throw std::runtime_error("NoFences couldn't show the menu for " + target + ": Windows reported " + hresultText(result) + ".");
    }
    ComPtr<IContextMenu> contextMenu(rawMenu, release<IContextMenu>);

    HMENU rawPopup = CreatePopupMenu();
    if (!rawPopup) {
        throw std::runtime_error("NoFences couldn't show the menu for " + target + ": the menu couldn't be created.");
    }
    std::unique_ptr<HMENU__, decltype(&DestroyMenu)> popup(rawPopup, DestroyMenu);

    result = contextMenu->QueryContextMenu(popup.get(), 0, kShellFirstId, kShellLastId, CMF_NORMAL);
    if (FAILED(result)) {
        throw std::runtime_error("NoFences couldn't show the menu for " + target + ": Windows reported " + hresultText(result) + ".");
    }
    if (!extraItems.empty()) {
        if (GetMenuItemCount(popup.get()) > 0) {
            AppendMenuW(popup.get(), MF_SEPARATOR, 0, nullptr);
        }
        for (std::size_t i = 0; i < extraItems.size(); ++i) {
            AppendMenuW(popup.get(), MF_STRING, kExtraFirstId + static_cast<UINT>(i), toWide(extraItems[i]).c_str());
        }
    }

    const WNDPROC previous = reinterpret_cast<WNDPROC>(GetWindowLongPtrW(owner, GWLP_WNDPROC));
    const auto point = cursorPosition();
    if (!previous || !point) {
        throw std::runtime_error("NoFences couldn't show the menu for " + target + ".");
    }

    // The handlers are held for as long as the menu is open. Each interface is asked for on its own, since the newer one isn't
    // always there.
    IContextMenu2* rawHandler2 = nullptr;
    IContextMenu3* rawHandler3 = nullptr;
    contextMenu->QueryInterface(IID_PPV_ARGS(&rawHandler2));
    contextMenu->QueryInterface(IID_PPV_ARGS(&rawHandler3));
    ComPtr<IContextMenu2> handler2(rawHandler2, release<IContextMenu2>);
    ComPtr<IContextMenu3> handler3(rawHandler3, release<IContextMenu3>);

    UINT chosen = 0;
    {
        MenuOwnerScope scope(owner, previous);
        menuHandler2 = handler2.get();
        menuHandler3 = handler3.get();
        SetWindowLongPtrW(owner, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(menuOwnerProc));
        chosen = static_cast<UINT>(TrackPopupMenuEx(popup.get(), TPM_RETURNCMD | TPM_RIGHTBUTTON, point->first, point->second, owner, nullptr));
        // Without this message, a menu that was dismissed by a click elsewhere can stay open.
        PostMessageW(owner, WM_NULL, 0, 0);
    }

    if (chosen == 0) {
        return std::nullopt;
    }
    if (chosen >= kExtraFirstId) {
        return static_cast<std::size_t>(chosen - kExtraFirstId);
    }

    // The shell's verbs are numbered from zero, counting from the first id it was given.
    CMINVOKECOMMANDINFOEX invoke{};
    invoke.cbSize = sizeof(invoke);
    invoke.fMask = CMIC_MASK_UNICODE;
    invoke.hwnd = owner;
    invoke.lpVerb = MAKEINTRESOURCEA(chosen - kShellFirstId);
    invoke.lpVerbW = MAKEINTRESOURCEW(chosen - kShellFirstId);
    invoke.nShow = SW_SHOWNORMAL;
    result = contextMenu->InvokeCommand(reinterpret_cast<CMINVOKECOMMANDINFO*>(&invoke));
    if (FAILED(result)) {
        throw std::runtime_error("NoFences couldn't run " + target + " from its menu: Windows reported " + hresultText(result) + ".");
    }
    return std::nullopt;
}

std::vector<std::filesystem::path> steamRoots() {
    std::vector<std::filesystem::path> roots;
    wchar_t path[1024] = {};
    DWORD bytes = sizeof(path);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, path, &bytes) == ERROR_SUCCESS) {
        roots.emplace_back(path);
    }
    return roots;
}

std::optional<std::vector<unsigned char>> pictureIconPng(const std::filesystem::path& picture) {
    if (!gdiPlusReady()) {
        return std::nullopt;
    }
    Gdiplus::Bitmap source(picture.c_str());
    if (source.GetLastStatus() != Gdiplus::Ok || source.GetWidth() == 0 || source.GetHeight() == 0) {
        return std::nullopt;
    }
    // Scaled to fit the square, centred, so a tall or wide picture keeps its shape.
    const float scale = std::min(static_cast<float>(kIconSize) / source.GetWidth(), static_cast<float>(kIconSize) / source.GetHeight());
    const float width = source.GetWidth() * scale;
    const float height = source.GetHeight() * scale;
    Gdiplus::Bitmap canvas(kIconSize, kIconSize, PixelFormat32bppARGB);
    Gdiplus::Graphics graphics(&canvas);
    graphics.Clear(Gdiplus::Color(0, 0, 0, 0));
    graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    graphics.DrawImage(&source, (kIconSize - width) / 2, (kIconSize - height) / 2, width, height);
    return savePng(canvas);
}

// The icon's pixels with their alpha channel. GDI+'s own conversion of an icon drops the alpha, so transparent pixels come out black.
// An icon with no alpha at all (an older, mask-only one) is converted the usual way.
std::unique_ptr<Gdiplus::Bitmap> iconBitmap(HICON icon) {
    ICONINFO iconInfo{};
    if (GetIconInfo(icon, &iconInfo) && iconInfo.hbmColor) {
        BITMAP size{};
        GetObjectW(iconInfo.hbmColor, sizeof(size), &size);
        BITMAPINFO header{};
        header.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        header.bmiHeader.biWidth = size.bmWidth;
        header.bmiHeader.biHeight = -size.bmHeight;  // top-down rows
        header.bmiHeader.biPlanes = 1;
        header.bmiHeader.biBitCount = 32;
        header.bmiHeader.biCompression = BI_RGB;
        std::vector<unsigned char> pixels(static_cast<size_t>(size.bmWidth) * size.bmHeight * 4);
        HDC screen = GetDC(nullptr);
        const int lines = GetDIBits(screen, iconInfo.hbmColor, 0, size.bmHeight, pixels.data(), &header, DIB_RGB_COLORS);
        ReleaseDC(nullptr, screen);
        DeleteObject(iconInfo.hbmColor);
        DeleteObject(iconInfo.hbmMask);
        bool hasAlpha = false;
        for (size_t i = 3; i < pixels.size(); i += 4) {
            hasAlpha = hasAlpha || pixels[i] != 0;
        }
        if (lines == size.bmHeight && hasAlpha) {
            // The bitmap only borrows the pixels, so it's copied before they go.
            Gdiplus::Bitmap source(size.bmWidth, size.bmHeight, size.bmWidth * 4, PixelFormat32bppARGB, pixels.data());
            if (Gdiplus::Bitmap* copy = source.Clone(0, 0, size.bmWidth, size.bmHeight, PixelFormat32bppARGB)) {
                return std::unique_ptr<Gdiplus::Bitmap>(copy);
            }
        }
    }
    return std::make_unique<Gdiplus::Bitmap>(icon);
}

std::optional<std::vector<unsigned char>> systemIconPng(const std::string& entry) {
    if (!gdiPlusReady()) {
        return std::nullopt;
    }
    std::error_code error;
    // The shell's icon. The file's type decides it, so a link and a folder use their type's icon without touching the disk.
    SHFILEINFOW info{};
    UINT flags = SHGFI_ICON | SHGFI_LARGEICON;
    DWORD attributes = 0;
    std::wstring path = toWide(entry);
    if (isLink(entry)) {
        path = L"link.url";
        attributes = FILE_ATTRIBUTE_NORMAL;
        flags |= SHGFI_USEFILEATTRIBUTES;
    } else if (std::filesystem::is_directory(pathFromUtf8(entry), error)) {
        attributes = FILE_ATTRIBUTE_DIRECTORY;
        flags |= SHGFI_USEFILEATTRIBUTES;
    }
    if (!SHGetFileInfoW(path.c_str(), attributes, &info, sizeof(info), flags) || !info.hIcon) {
        return std::nullopt;
    }
    const auto icon = iconBitmap(info.hIcon);
    DestroyIcon(info.hIcon);
    return savePng(*icon);
}

std::optional<std::vector<unsigned char>> themeIconPng(const std::string&) {
    return std::nullopt;
}

bool claimSingleInstance(const std::filesystem::path&) {
    // The mutex is kept open until the program exits, which is what keeps the second start out.
    static const bool first = [] {
        CreateMutexW(nullptr, TRUE, L"NoFences.SingleInstance");
        return GetLastError() != ERROR_ALREADY_EXISTS;
    }();
    return first;
}

}  // namespace nofences
