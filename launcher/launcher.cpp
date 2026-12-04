#include <windows.h>
#include <bcrypt.h>
#include <commctrl.h>
#include <shlobj.h>
#include <xinput.h>
#include <openxr/openxr.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "resource_ids.h"
#include "../game_protocol.h"

namespace {

namespace fs = std::filesystem;
using Bytes = std::vector<unsigned char>;
using Digest = std::array<unsigned char, 32>;
using Microsoft::WRL::ComPtr;

struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle() = default;
    explicit Handle(HANDLE handle) : value(handle) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};

struct Options {
    fs::path source;
    fs::path halo;
    bool vr = true;
    bool supersampling = true;
    int gameplayHz = txk::defaultGameplayHz;
};

struct Launch {
    Handle lock;
    Handle process;
    fs::path log;
};

fs::path executableDirectory() {
    std::wstring path(32768, L'\0');
    const auto count = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (!count || count >= path.size()) throw std::runtime_error("Could not locate the launcher.");
    path.resize(count);
    return fs::path(path).parent_path();
}

fs::path defaultProfile() {
    PWSTR path = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path))) {
        throw std::runtime_error("Could not locate Local AppData.");
    }
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owner(path, CoTaskMemFree);
    return fs::path(path) / L"TxK Mod";
}

bool containsPath(const fs::path& directory, const fs::path& path) {
    const auto root = fs::weakly_canonical(directory);
    const auto child = fs::weakly_canonical(path);
    const auto mismatch = std::mismatch(root.begin(), root.end(), child.begin(), child.end(),
        [](const auto& a, const auto& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; });
    return mismatch.first == root.end();
}

std::wstring setting(const fs::path& profile, const wchar_t* key, const wchar_t* fallback = L"") {
    std::wstring value(32768, L'\0');
    const auto ini = profile / L"launcher.ini";
    value.resize(GetPrivateProfileStringW(L"Launcher", key, fallback, value.data(),
                                         static_cast<DWORD>(value.size()), ini.c_str()));
    return value;
}

Options loadOptions(const fs::path& profile) {
    Options options;
    options.source = setting(profile, L"Source");
    options.vr = setting(profile, L"Mode", L"vr") == L"vr";
    options.supersampling = setting(profile, L"Supersampling", L"on") == L"on";
    if (options.source.empty() && fs::is_regular_file(executableDirectory() / L"TxK-DK2.exe")) {
        options.source = executableDirectory();
    }
    return options;
}

void saveOptions(const fs::path& profile, const Options& options) {
    fs::create_directories(profile);
    const auto ini = profile / L"launcher.ini";
    if (!fs::exists(ini)) {
        // Profile APIs preserve Unicode when the INI starts with a UTF-16 BOM.
        std::ofstream file(ini, std::ios::binary);
        file.write("\xff\xfe", 2);
    }
    if (!WritePrivateProfileStringW(L"Launcher", L"Source", options.source.c_str(), ini.c_str()) ||
        !WritePrivateProfileStringW(L"Launcher", L"Mode", options.vr ? L"vr" : L"monitor", ini.c_str()) ||
        !WritePrivateProfileStringW(L"Launcher", L"Supersampling", options.supersampling ? L"on" : L"off", ini.c_str())) {
        throw std::runtime_error("Could not save launcher settings.");
    }
}

Bytes resource(int id) {
    const auto ref = FindResourceW(nullptr, MAKEINTRESOURCEW(id), RT_RCDATA);
    const auto data = ref ? LoadResource(nullptr, ref) : nullptr;
    const auto* begin = data ? static_cast<const unsigned char*>(LockResource(data)) : nullptr;
    if (!begin) throw std::runtime_error("The launcher package is incomplete.");
    return {begin, begin + SizeofResource(nullptr, ref)};
}

Bytes readBytes(const fs::path& path) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size < 0) throw std::runtime_error("Could not open a required game file.");
    Bytes bytes(static_cast<size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()), size)) {
        throw std::runtime_error("Could not read a required game file.");
    }
    return bytes;
}

Digest hash(const Bytes& bytes) {
    static BCRYPT_ALG_HANDLE algorithm = [] {
        BCRYPT_ALG_HANDLE value = nullptr;
        if (BCryptOpenAlgorithmProvider(&value, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) {
            throw std::runtime_error("Could not start file verification.");
        }
        return value;
    }();
    Digest digest{};
    if (BCryptHash(algorithm, nullptr, 0, const_cast<unsigned char*>(bytes.data()),
                   static_cast<ULONG>(bytes.size()), digest.data(), static_cast<ULONG>(digest.size())) < 0) {
        throw std::runtime_error("Could not verify a game file.");
    }
    return digest;
}

std::uint32_t readNumber(const Bytes& data, size_t& offset) {
    if (data.size() - offset < 4) throw std::runtime_error("The launcher patch is incomplete.");
    std::uint32_t number{};
    for (unsigned i = 0; i < 4; ++i) number |= std::uint32_t(data[offset++]) << (i * 8);
    return number;
}

Bytes applyPatch(const Bytes& original, const Bytes& patch, const char* mismatch) {
    size_t offset = 0;
    const auto length = readNumber(patch, offset);
    if (patch.size() - offset < 64) throw std::runtime_error("The launcher patch is incomplete.");
    const auto originalHash = hash(original);
    if (!std::equal(originalHash.begin(), originalHash.end(), patch.begin() + offset)) {
        throw std::runtime_error(mismatch);
    }
    const auto finalHash = patch.begin() + offset + 32;
    offset += 64;
    Bytes result;
    result.reserve(length);
    size_t cursor = 0;
    while (offset < patch.size()) {
        const auto start = readNumber(patch, offset);
        const auto remove = readNumber(patch, offset);
        const auto insert = readNumber(patch, offset);
        if (start < cursor || start > original.size() || remove > original.size() - start ||
            insert > patch.size() - offset) {
            throw std::runtime_error("The launcher patch contains an invalid edit.");
        }
        result.insert(result.end(), original.begin() + cursor, original.begin() + start);
        result.insert(result.end(), patch.begin() + offset, patch.begin() + offset + insert);
        cursor = start + remove;
        offset += insert;
    }
    result.insert(result.end(), original.begin() + cursor, original.end());
    const auto digest = hash(result);
    if (result.size() != length || !std::equal(digest.begin(), digest.end(), finalHash)) {
        throw std::runtime_error("The patched file did not pass verification.");
    }
    return result;
}

void writeBytes(const fs::path& path, const Bytes& bytes) {
    if (fs::is_regular_file(path) && fs::file_size(path) == bytes.size() && readBytes(path) == bytes) return;
    auto temporary = path;
    temporary += L".tmp";
    std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
    file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    file.close();
    if (!file || !MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        throw std::runtime_error("Could not write the local game copy.");
    }
}

void syncFile(const fs::path& source, const fs::path& destination) {
    const auto modified = fs::last_write_time(source);
    if (fs::is_regular_file(destination) && fs::file_size(source) == fs::file_size(destination) &&
        modified == fs::last_write_time(destination)) return;
    fs::copy_file(source, destination, fs::copy_options::overwrite_existing);
    fs::last_write_time(destination, modified);
}

void syncAssets(const fs::path& source, const fs::path& destination) {
    const fs::path vector = L"Graphics/Shaders/Vectors2_gs.cso";
    const fs::path halo = L"Assets/TheDot64.dds";
    for (const auto* directory : {L"Assets", L"Graphics"}) {
        fs::create_directories(destination / directory);
        for (const auto& entry : fs::recursive_directory_iterator(source / directory)) {
            const auto relative = entry.path().lexically_relative(source);
            if (entry.is_directory()) fs::create_directories(destination / relative);
            if (entry.is_regular_file() && relative != vector && relative != halo) {
                syncFile(entry.path(), destination / relative);
            }
        }
    }
    syncFile(source / L"fmod.dll", destination / L"fmod.dll");
}

fs::path demoFolder(fs::path source) {
    if (fs::is_regular_file(source)) source = source.parent_path();
    if (source.empty() || !fs::is_regular_file(source / L"TxK-DK2.exe") ||
        !fs::is_directory(source / L"Assets") || !fs::is_directory(source / L"Graphics") ||
        !fs::is_regular_file(source / L"fmod.dll")) {
        throw std::runtime_error("Select the original January 2015 TxK VR demo folder.");
    }
    return fs::canonical(source);
}

fs::path prepare(const fs::path& profile, const Options& options) {
    const auto source = demoFolder(options.source);
    const auto destination = fs::weakly_canonical(profile / L"Game");
    if (containsPath(source, destination)) {
        throw std::runtime_error("Choose a launcher data folder outside the original demo.");
    }
    const auto stock = readBytes(source / L"TxK-DK2.exe");
    const auto executable = applyPatch(stock, resource(options.vr ? IDR_VR_PATCH : IDR_DESKTOP_PATCH),
                                       "This launcher needs the January 16, 2015 TxK-DK2.exe.");
    const fs::path vector = L"Graphics/Shaders/Vectors2_gs.cso";
    const auto shader = applyPatch(readBytes(source / vector), resource(IDR_VECTOR_PATCH),
                                   "The original TxK vector shader is missing or modified.");
    auto halo = options.halo;
    if (halo.empty()) {
        halo = executableDirectory() / L"TxKLauncher.halo.dds";
        if (!fs::is_regular_file(halo)) halo = source / L"Assets/TheDot64.dds";
    }
    const auto texture = readBytes(halo);
    if (texture.size() < 128 || std::string(texture.begin(), texture.begin() + 4) != "DDS ") {
        throw std::runtime_error("The halo mask must be a DDS texture.");
    }
    syncAssets(source, destination);
    const auto game = destination / (options.vr ? L"TxK-Stereo-Capture.exe" : L"TxK-Desktop.exe");
    writeBytes(game, executable);
    writeBytes(destination / vector, shader);
    writeBytes(destination / L"Assets/TheDot64.dds", texture);
    writeBytes(destination / L"txk_game_capture.dll", resource(IDR_GAME_BRIDGE));
    if (options.vr) {
        writeBytes(destination / L"txk_openxr_probe.exe", resource(IDR_OPENXR_HOST));
    } else {
        writeBytes(destination / L"TxK-Desktop.exe.manifest", resource(IDR_DESKTOP_MANIFEST));
    }
    return game;
}

std::wstring quoted(const fs::path& path) {
    return L"\"" + path.wstring() + L"\"";
}

std::unique_ptr<Launch> launchGame(const fs::path& profile, const Options& options) {
    auto launch = std::make_unique<Launch>();
    fs::create_directories(profile);
    launch->lock.value = CreateFileW((profile / L"game.lock").c_str(), GENERIC_WRITE, 0, nullptr,
                                     OPEN_ALWAYS, FILE_ATTRIBUTE_HIDDEN, nullptr);
    if (launch->lock.value == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("TxK is already running or its data folder is unavailable.");
    }
    const auto game = prepare(profile, options);
    const auto folder = game.parent_path();
    const auto executable = options.vr ? folder / L"txk_openxr_probe.exe" : game;
    std::wstring command = quoted(executable);
    if (options.vr) {
        command += L" --game " + quoted(game) + L" 0 auto " + (options.supersampling ? L"2" : L"1");
        command += L" --gameplay-hz ";
    } else {
        command += L" --txk-gameplay-hz ";
    }
    command += std::to_wstring(options.gameplayHz);
    SECURITY_ATTRIBUTES security{sizeof(security), nullptr, TRUE};
    launch->log = profile / (options.vr ? L"openxr.log" : L"monitor.log");
    Handle log(CreateFileW(launch->log.c_str(), GENERIC_WRITE, FILE_SHARE_READ, &security,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &security,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (log.value == INVALID_HANDLE_VALUE || input.value == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("Could not prepare the game log.");
    }
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = input.value;
    startup.hStdOutput = log.value;
    startup.hStdError = log.value;
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(executable.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                        nullptr, folder.c_str(), &startup, &info)) {
        throw std::runtime_error("Windows could not start TxK. Check the game prerequisites.");
    }
    CloseHandle(info.hThread);
    launch->process.value = info.hProcess;
    return launch;
}

std::wstring widen(const char* text) {
    const int length = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (!length) return L"Unknown error.";
    std::wstring result(length, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, -1, result.data(), length);
    result.pop_back();
    return result;
}

std::wstring headsetStatus() {
    XrInstanceCreateInfo create{XR_TYPE_INSTANCE_CREATE_INFO};
    constexpr char name[] = "TxK Launcher";
    std::copy(std::begin(name), std::end(name), create.applicationInfo.applicationName);
    create.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    struct Instance {
        XrInstance value = XR_NULL_HANDLE;
        ~Instance() { if (value != XR_NULL_HANDLE) xrDestroyInstance(value); }
    } instance;
    const auto created = xrCreateInstance(&create, &instance.value);
    if (created == XR_ERROR_RUNTIME_UNAVAILABLE) return L"No OpenXR runtime detected";
    if (XR_FAILED(created)) return L"OpenXR runtime could not be opened";

    XrSystemGetInfo info{XR_TYPE_SYSTEM_GET_INFO};
    info.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    const auto found = xrGetSystem(instance.value, &info, &system);
    if (found == XR_ERROR_FORM_FACTOR_UNAVAILABLE) return L"No VR hardware detected";
    if (XR_FAILED(found)) return L"OpenXR could not query the headset";
    XrSystemProperties properties{XR_TYPE_SYSTEM_PROPERTIES};
    if (XR_FAILED(xrGetSystemProperties(instance.value, system, &properties)) || !properties.systemName[0]) {
        return L"VR hardware detected";
    }
    return L"VR hardware detected: " + widen(properties.systemName);
}

fs::path chooseFolder(HWND owner, const fs::path& current) {
    ComPtr<IFileOpenDialog> dialog;
    if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) {
        return {};
    }
    dialog->SetTitle(L"Locate the original TxK VR demo");
    dialog->SetOptions(FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
    ComPtr<IShellItem> initial;
    if (!current.empty() && SUCCEEDED(SHCreateItemFromParsingName(current.c_str(), nullptr,
                                                                  IID_PPV_ARGS(&initial)))) {
        dialog->SetFolder(initial.Get());
    }
    if (FAILED(dialog->Show(owner))) return {};
    ComPtr<IShellItem> result;
    PWSTR path = nullptr;
    if (FAILED(dialog->GetResult(&result)) || FAILED(result->GetDisplayName(SIGDN_FILESYSPATH, &path))) return {};
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> pathOwner(path, CoTaskMemFree);
    return path;
}

constexpr wchar_t windowClass[] = L"TxKModLauncher";
constexpr int idVr = 1001;
constexpr int idMonitor = 1002;
constexpr int idSupersampling = 1003;
constexpr int idSource = 1004;
constexpr int idRefresh = 1005;
constexpr int idPlay = IDOK;
constexpr UINT headsetResult = WM_APP + 1;
constexpr COLORREF bannerColor = RGB(31, 27, 43);
constexpr COLORREF accentColor = RGB(172, 103, 207);

struct Window {
    fs::path profile;
    Options options;
    std::unique_ptr<Launch> launch;
    HWND handle{};
    HWND vr{}, monitor{}, supersampling{}, hardware{}, controller{}, sourceLabel{}, refresh{}, play{};
    HFONT normalFont{}, headingFont{};
    int dpi = 96;
    bool controllerFound = false;
    bool checkingHeadset = false;

    int px(int value) const { return MulDiv(value, dpi, 96); }

    HWND control(const wchar_t* type, const wchar_t* label, DWORD style,
                 int x, int y, int width, int height, int id = 0) const {
        auto child = CreateWindowExW(0, type, label, WS_CHILD | WS_VISIBLE | style,
                                    px(x), px(y), px(width), px(height), handle,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
        SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(normalFont), TRUE);
        return child;
    }

    void updateController() {
        XINPUT_STATE state{};
        controllerFound = XInputGetState(0, &state) == ERROR_SUCCESS;
        SetWindowTextW(controller, controllerFound ? L"Controller detected" : L"No controller detected");
        InvalidateRect(controller, nullptr, TRUE);
    }

    void updateOptions() {
        SendMessageW(vr, BM_SETCHECK, options.vr ? BST_CHECKED : BST_UNCHECKED, 0);
        SendMessageW(monitor, BM_SETCHECK, options.vr ? BST_UNCHECKED : BST_CHECKED, 0);
        SendMessageW(supersampling, BM_SETCHECK, options.supersampling ? BST_CHECKED : BST_UNCHECKED, 0);
        EnableWindow(supersampling, options.vr);
        const auto label = options.source.empty() ? L"Original TxK demo folder not selected" : options.source.wstring();
        SetWindowTextW(sourceLabel, label.c_str());
    }

    void detectHeadset() {
        if (checkingHeadset) return;
        checkingHeadset = true;
        EnableWindow(refresh, FALSE);
        SetWindowTextW(hardware, L"Checking OpenXR hardware\u2026");
        const auto recipient = handle;
        std::thread([recipient] {
            auto result = std::make_unique<std::wstring>(headsetStatus());
            if (PostMessageW(recipient, headsetResult, 0, reinterpret_cast<LPARAM>(result.get()))) {
                result.release();
            }
        }).detach();
    }

    void populate() {
        normalFont = CreateFontW(-px(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        headingFont = CreateFontW(-px(34), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        control(L"STATIC", L"Play on", SS_CENTERIMAGE, 24, 102, 82, 26);
        vr = control(L"BUTTON", L"VR", BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP, 110, 102, 95, 26, idVr);
        monitor = control(L"BUTTON", L"Monitor", BS_AUTORADIOBUTTON, 215, 102, 130, 26, idMonitor);
        supersampling = control(L"BUTTON", L"2\u00d7 supersampling", BS_AUTOCHECKBOX | WS_GROUP | WS_TABSTOP,
                                110, 136, 236, 24, idSupersampling);
        hardware = control(L"STATIC", L"", SS_CENTERIMAGE | SS_ENDELLIPSIS, 24, 183, 320, 23);
        controller = control(L"STATIC", L"", SS_CENTERIMAGE, 24, 209, 318, 22);
        refresh = control(L"BUTTON", L"Refresh", BS_PUSHBUTTON | WS_TABSTOP, 355, 183, 81, 24, idRefresh);
        sourceLabel = control(L"STATIC", L"", SS_CENTERIMAGE | SS_PATHELLIPSIS, 24, 254, 412, 22);
        control(L"BUTTON", L"Locate TxK Demo\u2026", BS_PUSHBUTTON | WS_TABSTOP, 24, 286, 145, 34, idSource);
        play = control(L"BUTTON", L"Play", BS_DEFPUSHBUTTON | WS_TABSTOP, 329, 286, 107, 34, idPlay);
        updateOptions();
        updateController();
        detectHeadset();
        SetTimer(handle, 1, 900, nullptr);
        SetFocus(play);
    }

    void draw() const {
        PAINTSTRUCT paint{};
        const auto dc = BeginPaint(handle, &paint);
        RECT client{};
        GetClientRect(handle, &client);
        RECT banner{0, 0, client.right, px(82)};
        auto fill = CreateSolidBrush(bannerColor);
        FillRect(dc, &banner, fill);
        DeleteObject(fill);
        RECT stripe{0, banner.bottom - px(3), client.right, banner.bottom};
        fill = CreateSolidBrush(accentColor);
        FillRect(dc, &stripe, fill);
        DeleteObject(fill);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        const auto oldFont = SelectObject(dc, headingFont);
        constexpr wchar_t title[] = L"TxK";
        TextOutW(dc, px(24), px(9), title, 3);
        SelectObject(dc, normalFont);
        SetTextColor(dc, RGB(221, 205, 235));
        constexpr wchar_t subtitle[] = L"OpenXR & Desktop Mod";
        TextOutW(dc, px(25), px(54), subtitle, static_cast<int>(std::size(subtitle) - 1));
        SelectObject(dc, oldFont);
        RECT separator{px(24), px(243), client.right - px(24), px(244)};
        FillRect(dc, &separator, GetSysColorBrush(COLOR_3DLIGHT));
        EndPaint(handle, &paint);
    }

    void selectSource() {
        const auto selected = chooseFolder(handle, options.source);
        if (!selected.empty()) {
            const auto source = demoFolder(selected);
            if (containsPath(source, profile)) {
                throw std::runtime_error("Choose a launcher data folder outside the original demo.");
            }
            options.source = source;
            saveOptions(profile, options);
            updateOptions();
        }
    }

    void start() {
        if (options.source.empty()) selectSource();
        if (options.source.empty()) return;
        SetWindowTextW(play, L"Starting\u2026");
        EnableWindow(play, FALSE);
        UpdateWindow(play);
        try {
            saveOptions(profile, options);
            launch = launchGame(profile, options);
            DestroyWindow(handle);
        } catch (...) {
            EnableWindow(play, TRUE);
            SetWindowTextW(play, L"Play");
            throw;
        }
    }
};

LRESULT CALLBACK windowProcedure(HWND handle, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* window = reinterpret_cast<Window*>(GetWindowLongPtrW(handle, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        window = static_cast<Window*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
        window->handle = handle;
        SetWindowLongPtrW(handle, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(window));
    }
    if (!window) return DefWindowProcW(handle, message, wparam, lparam);
    try {
        switch (message) {
        case WM_CREATE:
            window->populate();
            return 0;
        case WM_PAINT:
            window->draw();
            return 0;
        case WM_CTLCOLORSTATIC:
            if (reinterpret_cast<HWND>(lparam) == window->controller && !window->controllerFound) {
                SetTextColor(reinterpret_cast<HDC>(wparam), RGB(163, 55, 27));
            }
            SetBkColor(reinterpret_cast<HDC>(wparam), GetSysColor(COLOR_BTNFACE));
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_BTNFACE));
        case headsetResult: {
            std::unique_ptr<std::wstring> status(reinterpret_cast<std::wstring*>(lparam));
            SetWindowTextW(window->hardware, status->c_str());
            EnableWindow(window->refresh, TRUE);
            window->checkingHeadset = false;
            return 0;
        }
        case WM_TIMER:
        case WM_DEVICECHANGE:
            window->updateController();
            return 0;
        case WM_COMMAND:
            switch (LOWORD(wparam)) {
            case idVr:
            case idMonitor:
                window->options.vr = LOWORD(wparam) == idVr;
                window->updateOptions();
                return 0;
            case idSupersampling:
                window->options.supersampling = SendMessageW(window->supersampling, BM_GETCHECK, 0, 0) == BST_CHECKED;
                return 0;
            case idRefresh:
                window->updateController();
                window->detectHeadset();
                return 0;
            case idSource:
                window->selectSource();
                return 0;
            case idPlay:
                window->start();
                return 0;
            case IDCANCEL:
                DestroyWindow(handle);
                return 0;
            }
            break;
        case WM_DESTROY:
            KillTimer(handle, 1);
            DeleteObject(window->headingFont);
            DeleteObject(window->normalFont);
            PostQuitMessage(0);
            return 0;
        }
    } catch (const std::exception& error) {
        MessageBoxW(handle, widen(error.what()).c_str(), L"TxK Launcher", MB_OK | MB_ICONERROR);
        if (message == WM_CREATE) return -1;
        return 0;
    }
    return DefWindowProcW(handle, message, wparam, lparam);
}

std::unique_ptr<Launch> showLauncher(HINSTANCE instance, const fs::path& profile, Options options) {
    Window window;
    window.profile = profile;
    window.options = std::move(options);
    SetProcessDPIAware();
    const auto dc = GetDC(nullptr);
    if (dc) {
        window.dpi = GetDeviceCaps(dc, LOGPIXELSX);
        ReleaseDC(nullptr, dc);
    }
    WNDCLASSEXW type{};
    type.cbSize = sizeof(type);
    type.hInstance = instance;
    type.lpfnWndProc = windowProcedure;
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    type.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    type.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    type.lpszClassName = windowClass;
    if (!RegisterClassExW(&type)) throw std::runtime_error("Could not create the launcher window.");
    constexpr DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT size{0, 0, window.px(460), window.px(342)};
    AdjustWindowRectEx(&size, style, FALSE, WS_EX_CONTROLPARENT);
    const auto handle = CreateWindowExW(WS_EX_CONTROLPARENT, windowClass, L"TxK Launcher", style,
                                        CW_USEDEFAULT, CW_USEDEFAULT, size.right - size.left,
                                        size.bottom - size.top, nullptr, nullptr, instance, &window);
    if (!handle) throw std::runtime_error("Could not open the launcher window.");
    ShowWindow(handle, SW_SHOW);
    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(handle, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return std::move(window.launch);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
    const auto com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    fs::path profile;
    bool silent = false;
    int result = 0;
    try {
        int count = 0;
        auto arguments = CommandLineToArgvW(GetCommandLineW(), &count);
        if (!arguments) throw std::runtime_error("Could not read launcher arguments.");
        std::unique_ptr<wchar_t*, decltype(&LocalFree)> owner(arguments, LocalFree);
        for (int i = 1; i < count; i += 2) {
            if (std::wstring(arguments[i]) == L"--launch") silent = true;
            if (std::wstring(arguments[i]) == L"--data-dir" && i + 1 < count) profile = fs::absolute(arguments[i + 1]);
        }
        if (profile.empty()) profile = defaultProfile();
        auto options = loadOptions(profile);
        for (int i = 1; i < count; i += 2) {
            const std::wstring flag = arguments[i];
            if (i + 1 == count || std::wstring(arguments[i + 1]).rfind(L"--", 0) == 0) {
                throw std::runtime_error("A launcher option is missing its value.");
            }
            const std::wstring value = arguments[i + 1];
            if (flag == L"--data-dir") continue;
            if (flag == L"--source") options.source = fs::absolute(value);
            else if (flag == L"--halo") options.halo = fs::absolute(value);
            else if (flag == L"--launch" && (value == L"vr" || value == L"monitor")) options.vr = value == L"vr";
            else if (flag == L"--ssaa" && (value == L"on" || value == L"off")) options.supersampling = value == L"on";
            else if (flag == L"--gameplay-hz") {
                options.gameplayHz = txk::parseGameplayHz(value);
                if (!options.gameplayHz) throw std::runtime_error("--gameplay-hz accepts 60 or 75.");
            }
            else throw std::runtime_error("Unrecognized launcher option or value.");
        }
        if (!options.source.empty()) {
            const auto directory = fs::is_regular_file(options.source) ? options.source.parent_path() : options.source;
            if (containsPath(directory, profile)) {
                profile.clear();
                throw std::runtime_error("Choose a launcher data folder outside the original demo.");
            }
        }
        auto launch = silent ? launchGame(profile, options) : showLauncher(instance, profile, options);
        if (launch) {
            WaitForSingleObject(launch->process.value, INFINITE);
            DWORD exitCode = 0;
            GetExitCodeProcess(launch->process.value, &exitCode);
            result = static_cast<int>(exitCode);
            if (exitCode && !silent) {
                const auto message = L"TxK exited early. See the game log for details.\n\n" + launch->log.wstring();
                MessageBoxW(nullptr, message.c_str(), L"TxK Launcher", MB_OK | MB_ICONWARNING);
            }
        }
    } catch (const std::exception& error) {
        result = 1;
        if (!profile.empty()) {
            std::error_code ignored;
            fs::create_directories(profile, ignored);
            std::ofstream(profile / L"launcher.log", std::ios::app) << error.what() << '\n';
        }
        if (!silent) MessageBoxW(nullptr, widen(error.what()).c_str(), L"TxK Launcher", MB_OK | MB_ICONERROR);
    }
    if (SUCCEEDED(com)) CoUninitialize();
    return result;
}
