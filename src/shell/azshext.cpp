/// @file src/shell/azshext.cpp
/// @brief azshext.dll COM skeleton (TASK.md T6.1, codespec/specification/04 §1).
///
/// The DLL exports one apartment-threaded class implementing IShellExtInit +
/// IContextMenu3. QueryContextMenu builds the "AuroraZip" submenu from static
/// labels only; Invoke is deliberately left to T6.2 so explorer never runs a
/// task in-process. azapi is loaded dynamically and never linked: the loader is
/// present here to report its state, not to execute work.

#include "az/shell/azshext.h"

#include "az/shell/api_host.h"
#include "az/shell/host.h"

#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <windows.h>

#include <algorithm>
#include <new>
#include <string>
#include <vector>

namespace az::shell {
namespace {

constexpr CLSID kContextMenuClsid{
    0xD1F7B1A4, 0x6C2E, 0x4E5B, {0x9B, 0x1A, 0x1C, 0x4E, 0x6F, 0x5D, 0x3A, 0x72}};

constexpr GUID kIidShellExtInit{
    0x000214E8, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};

constexpr GUID kIidObjectWithSite{
    0xFC4801A3, 0x2BA9, 0x11CF, {0xA2, 0x29, 0x00, 0xAA, 0x00, 0x3D, 0x73, 0xE3}};

constexpr GUID kIidContextMenu3{
    0xBCAEA6C6, 0x11F9, 0x4C7F, {0x8C, 0x5B, 0x8B, 0x8C, 0x76, 0x90, 0x3D, 0xBC}};

HMODULE g_module = nullptr;
LONG g_object_count = 0;

const wchar_t *const kLabels[] = {
    L"Extract here",
    L"Smart extract",
    L"Extract to \"<name>\\\"",
    L"List and preview",
    L"Compress to ZIP",
    L"Compress to 7z",
    L"Add to archive...",
    L"Test integrity",
};

const wchar_t *const kVerbs[] = {
    L"AuroraZip.ExtractHere",
    L"AuroraZip.SmartExtract",
    L"AuroraZip.ExtractToNamedDir",
    L"AuroraZip.ListAndPreview",
    L"AuroraZip.CompressToZip",
    L"AuroraZip.CompressTo7z",
    L"AuroraZip.AddToArchive",
    L"AuroraZip.TestIntegrity",
};

const wchar_t *const kHelp[] = {
    L"Extract the selected archive next to itself",
    L"Choose extraction behaviour automatically",
    L"Extract into a folder named after the archive",
    L"Open the archive in AuroraZip and list its entries",
    L"Compress the selection into a ZIP archive",
    L"Compress the selection into a 7z archive",
    L"Open AuroraZip to configure a new archive",
    L"Check the selected archive for corruption",
};

constexpr UINT kCommandCount = static_cast<UINT>(std::size(kLabels));

auto utf8_to_wide(const std::string &text) -> std::wstring {
  if (text.empty()) {
    return {};
  }
  const int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                         nullptr, 0);
  if (length <= 0) {
    return {};
  }
  std::wstring wide(static_cast<std::size_t>(length), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), length);
  return wide;
}

auto json_escape(const std::string &text) -> std::string {
  std::string out;
  out.reserve(text.size() + 2);
  for (const char ch : text) {
    switch (ch) {
    case '"':
      out += "\\\"";
      break;
    case '\\':
      out += "\\\\";
      break;
    case '\n':
      out += "\\n";
      break;
    case '\r':
      out += "\\r";
      break;
    case '\t':
      out += "\\t";
      break;
    default:
      if (static_cast<unsigned char>(ch) < 0x20) {
        out += '?';
      } else {
        out += ch;
      }
    }
  }
  return out;
}

/// @brief Minimal az.jobspec.v1 document for the fields the menu sets.
auto job_json(const az::JobSpec &job) -> std::string {
  const char *action = "add";
  switch (job.action) {
  case az::AzAction::Extract:
    action = "extract";
    break;
  case az::AzAction::List:
    action = "list";
    break;
  case az::AzAction::Test:
    action = "test";
    break;
  default:
    action = "add";
    break;
  }
  const char *mode = "smart";
  switch (job.extract_mode) {
  case az::AzExtractMode::Here:
    mode = "here";
    break;
  case az::AzExtractMode::NamedDir:
    mode = "named-dir";
    break;
  case az::AzExtractMode::Flat:
    mode = "flat";
    break;
  default:
    mode = "smart";
    break;
  }
  std::string out = "{\"schema\":\"az.jobspec.v1\",\"action\":\"";
  out += action;
  out += "\",\"archive\":\"" + json_escape(job.archive) + "\",\"format\":\"" +
         json_escape(job.format) + "\",\"extract_mode\":\"" + mode +
         "\",\"overwrite\":\"ask\",\"yes\":";
  out += job.assume_yes ? "true" : "false";
  out += ",\"inputs\":[";
  for (std::size_t i = 0; i < job.inputs.size(); ++i) {
    if (i != 0) {
      out += ',';
    }
    out += '"' + json_escape(job.inputs[i]) + '"';
  }
  out += "]}";
  return out;
}

auto module_path() -> std::wstring {  wchar_t buffer[MAX_PATH * 4] = {};
  const DWORD length = GetModuleFileNameW(g_module, buffer, static_cast<DWORD>(std::size(buffer)));
  if (length == 0 || length >= std::size(buffer)) {
    return {};
  }
  return std::wstring{buffer, length};
}

/// @brief Absolute path of the GUI next to this DLL (empty when absent).
auto gui_path() -> std::wstring {
  std::wstring dir = module_path();
  if (dir.empty()) {
    return {};
  }
  const std::size_t slash = dir.find_last_of(L"\\/");
  if (slash == std::wstring::npos) {
    return {};
  }
  dir.resize(slash + 1);
  dir += L"aurorazip-gui.exe";
  return GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES ? std::wstring{} : dir;
}

/// @brief Write the JobSpec to a private temp file the GUI consumes and deletes.
auto write_job_file(const std::string &json) -> std::wstring {
  wchar_t temp[MAX_PATH] = {};
  if (GetTempPathW(static_cast<DWORD>(std::size(temp)), temp) == 0) {
    return {};
  }
  const std::wstring file = std::wstring{temp} + L"AuroraZip-job-" +
                            std::to_wstring(GetCurrentProcessId()) + L"-" +
                            std::to_wstring(GetTickCount64()) + L".azjob";
  HANDLE handle = CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_TEMPORARY, nullptr);
  if (handle == INVALID_HANDLE_VALUE) {
    return {};
  }
  DWORD written = 0;
  const bool ok = WriteFile(handle, json.data(), static_cast<DWORD>(json.size()), &written,
                            nullptr) != 0 &&
                  written == json.size();
  CloseHandle(handle);
  if (!ok) {
    DeleteFileW(file.c_str());
    return {};
  }
  return file;
}

/// @brief Hand one compiled JobSpec to a fresh GUI process (never run work here).
auto launch_gui_job(const std::string &json) -> bool {
  const std::wstring file = write_job_file(json);
  if (file.empty()) {
    return false;
  }
  const std::wstring gui = gui_path();
  std::wstring command = L"\"" + (gui.empty() ? std::wstring{L"aurorazip-gui.exe"} : gui) +
                         L"\" --job-file \"" + file + L"\"";
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  const BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0,
                                      nullptr, nullptr, &startup, &process);
  if (started != 0) {
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
  }
  DeleteFileW(file.c_str());
  return false;
}

/// @brief Hand one archive path to a fresh GUI process (list & preview).
auto launch_gui_open(const std::string &path) -> bool {
  if (path.empty()) {
    return false;
  }
  const std::wstring gui = gui_path();
  std::wstring command = L"\"" + (gui.empty() ? std::wstring{L"aurorazip-gui.exe"} : gui) +
                         L"\" --open \"" + utf8_to_wide(path) + L"\"";
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  const BOOL started = CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0,
                                      nullptr, nullptr, &startup, &process);
  if (started != 0) {
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
  }
  return false;
}

auto clsid_string() -> std::wstring {
  wchar_t buffer[64] = {};
  StringFromGUID2(kContextMenuClsid, buffer, static_cast<int>(std::size(buffer)));
  return buffer;
}

auto to_utf8(const std::wstring &wide) -> std::string {
  if (wide.empty()) {
    return {};
  }
  const int length = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()),
                                         nullptr, 0, nullptr, nullptr);
  if (length <= 0) {
    return {};
  }
  std::string out(static_cast<std::size_t>(length), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), static_cast<int>(wide.size()), out.data(), length,
                      nullptr, nullptr);
  return out;
}

/// @brief Read the CF_HDROP list selected in explorer.
auto selected_paths(IDataObject *data, std::vector<std::string> &out) -> bool {
  if (data == nullptr) {
    return false;
  }
  FORMATETC format{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
  STGMEDIUM medium{};
  if (FAILED(data->GetData(&format, &medium))) {
    return false;
  }
  HDROP drop = static_cast<HDROP>(GlobalLock(medium.hGlobal));
  if (drop == nullptr) {
    ReleaseStgMedium(&medium);
    return false;
  }
  const UINT count = DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0);
  out.reserve(count);
  for (UINT i = 0; i < count; ++i) {
    const UINT need = DragQueryFileW(drop, i, nullptr, 0);
    if (need == 0) {
      continue;
    }
    std::wstring path(static_cast<std::size_t>(need) + 1, L'\0');
    DragQueryFileW(drop, i, path.data(), need + 1);
    path.resize(need);
    out.push_back(to_utf8(path));
  }
  GlobalUnlock(medium.hGlobal);
  ReleaseStgMedium(&medium);
  return !out.empty();
}

class ContextMenu final : public IContextMenu3, public IShellExtInit, public IObjectWithSite {
  public:
    ContextMenu() { InterlockedIncrement(&g_object_count); }
    ContextMenu(const ContextMenu &) = delete;
    auto operator=(const ContextMenu &) -> ContextMenu & = delete;

    // IUnknown
    auto QueryInterface(REFIID riid, void **out) -> HRESULT override {
      if (out == nullptr) {
        return E_POINTER;
      }
      *out = nullptr;
      if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IContextMenu3) ||
          IsEqualIID(riid, kIidContextMenu3)) {
        *out = static_cast<IContextMenu3 *>(this);
      } else if (IsEqualIID(riid, IID_IContextMenu2) || IsEqualIID(riid, IID_IContextMenu)) {
        *out = static_cast<IContextMenu *>(this);
      } else if (IsEqualIID(riid, kIidShellExtInit)) {
        *out = static_cast<IShellExtInit *>(this);
      } else if (IsEqualIID(riid, kIidObjectWithSite)) {
        *out = static_cast<IObjectWithSite *>(this);
      }
      if (*out == nullptr) {
        return E_NOINTERFACE;
      }
      AddRef();
      return S_OK;
    }

    auto AddRef() -> ULONG override {
      return static_cast<ULONG>(InterlockedIncrement(&refs_));
    }

    auto Release() -> ULONG override {
      const ULONG now = static_cast<ULONG>(InterlockedDecrement(&refs_));
      if (now == 0) {
        delete this;
      }
      return now;
    }

    // IShellExtInit
    auto STDMETHODCALLTYPE Initialize(PCIDLIST_ABSOLUTE folder, IDataObject *data,
                                      HKEY prog_id) -> HRESULT override {
      (void)folder;
      (void)prog_id;
      paths_.clear();
      return selected_paths(data, paths_) ? S_OK : E_FAIL;
    }

    // IContextMenu3
    auto QueryContextMenu(HMENU menu, UINT index, UINT first_id, UINT last_id,
                          UINT flags) -> HRESULT override {
      if (menu == nullptr || (flags & CMF_DEFAULTONLY) != 0) {
        return S_OK;
      }
      if (first_id + kCommandCount - 1 > last_id) {
        return E_INVALIDARG;
      }
      // 动态加载只是骨架自检：这里只确认 azapi.dll 可解析，绝不执行任务。
      if (!loader_attempted_) {
        loader_attempted_ = true;
        std::string error;
        (void)host_.load(error);
      }
      HMENU submenu = CreatePopupMenu();
      if (submenu == nullptr) {
        return E_OUTOFMEMORY;
      }
      for (UINT i = 0; i < kCommandCount; ++i) {
        InsertMenuW(submenu, i, MF_BYPOSITION | MF_STRING, first_id + i, kLabels[i]);
      }
      InsertMenuW(menu, index, MF_BYPOSITION | MF_POPUP | MF_STRING,
                  reinterpret_cast<UINT_PTR>(submenu), L"AuroraZip");
      return MAKE_HRESULT(SEVERITY_SUCCESS, FACILITY_NULL, kCommandCount);
    }

    auto GetCommandString(UINT_PTR id, UINT type, UINT *reserved, LPSTR name,
                          UINT max) -> HRESULT override {
      (void)reserved;
      if (id >= kCommandCount || name == nullptr || max == 0) {
        return E_INVALIDARG;
      }
      const bool help = (type & GCS_HELPTEXT) != 0 &&
                        (type == GCS_HELPTEXTW || type == GCS_HELPTEXTA);
      const wchar_t *text = help ? kHelp[id] : kVerbs[id];
      if ((type & GCS_UNICODE) != 0 || type == GCS_VERBW || type == GCS_HELPTEXTW) {
        wcsncpy_s(reinterpret_cast<wchar_t *>(name), max / sizeof(wchar_t), text, _TRUNCATE);
      } else {
        WideCharToMultiByte(CP_ACP, 0, text, -1, name, static_cast<int>(max), nullptr, nullptr);
      }
      return S_OK;
    }

    auto InvokeCommand(CMINVOKECOMMANDINFO *info) -> HRESULT override {
      if (info == nullptr || HIWORD(reinterpret_cast<UINT_PTR>(info->lpVerb)) != 0) {
        return E_INVALIDARG;
      }
      const UINT command = LOWORD(reinterpret_cast<UINT_PTR>(info->lpVerb));
      if (command >= kCommandCount || paths_.empty()) {
        return E_INVALIDARG;
      }
      if (command == static_cast<UINT>(az::shell::MenuCommand::ListAndPreview)) {
        return launch_gui_open(paths_.front()) ? S_OK : E_FAIL;
      }
      // explorer 内不跑任务：把经典菜单选择编译成 JobSpec，交给同目录的
      // aurorazip-gui.exe --job-file 执行（T6.2 移交路径；轻任务直执行另列）。
      const az::JobSpec job =
          az::shell::build_job(static_cast<az::shell::MenuCommand>(command), paths_);
      if (!launch_gui_job(job_json(job))) {
        return E_FAIL;
      }
      return S_OK;
    }

    auto HandleMenuMsg(UINT message, WPARAM wparam, LPARAM lparam) -> HRESULT override {
      (void)message;
      (void)wparam;
      (void)lparam;
      return S_OK;
    }

    auto HandleMenuMsg2(UINT message, WPARAM wparam, LPARAM lparam, LRESULT *result) -> HRESULT override {
      (void)message;
      (void)wparam;
      (void)lparam;
      if (result != nullptr) {
        *result = 0;
      }
      return S_OK;
    }

    // IObjectWithSite
    auto SetSite(IUnknown *site) -> HRESULT override {
      if (site_ != nullptr) {
        site_->Release();
      }
      site_ = site;
      if (site_ != nullptr) {
        site_->AddRef();
      }
      return S_OK;
    }

    auto GetSite(REFIID riid, void **out) -> HRESULT override {
      if (out == nullptr) {
        return E_POINTER;
      }
      *out = nullptr;
      if (site_ == nullptr) {
        return E_FAIL;
      }
      return site_->QueryInterface(riid, out);
    }

  private:
    ~ContextMenu() { InterlockedDecrement(&g_object_count); }

    LONG refs_ = 1;
    IUnknown *site_ = nullptr;
    bool loader_attempted_ = false;
    ApiHost host_;
    std::vector<std::string> paths_;
};

class Factory final : public IClassFactory {
  public:
    auto QueryInterface(REFIID riid, void **out) -> HRESULT override {
      if (out == nullptr) {
        return E_POINTER;
      }
      *out = nullptr;
      if (!IsEqualIID(riid, IID_IUnknown) && !IsEqualIID(riid, IID_IClassFactory)) {
        return E_NOINTERFACE;
      }
      *out = this;
      AddRef();
      return S_OK;
    }
    auto AddRef() -> ULONG override { return 2; }
    auto Release() -> ULONG override { return 1; }

    auto CreateInstance(IUnknown *outer, REFIID riid, void **out) -> HRESULT override {
      if (out == nullptr) {
        return E_POINTER;
      }
      *out = nullptr;
      if (outer != nullptr) {
        return CLASS_E_NOAGGREGATION;
      }
      auto *menu = new (std::nothrow) ContextMenu();
      if (menu == nullptr) {
        return E_OUTOFMEMORY;
      }
      const HRESULT hr = menu->QueryInterface(riid, out);
      menu->Release();
      return hr;
    }

    auto LockServer(BOOL lock) -> HRESULT override {
      (void)lock;
      return S_OK;
    }
};

auto register_key(HKEY root, const std::wstring &subkey, const std::wstring &value) -> bool {
  HKEY key = nullptr;
  if (RegCreateKeyExW(root, subkey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) !=
      ERROR_SUCCESS) {
    return false;
  }
  const HRESULT hr = RegSetValueExW(key, nullptr, 0, REG_SZ,
                                    reinterpret_cast<const BYTE *>(value.c_str()),
                                    static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
  RegCloseKey(key);
  return hr == ERROR_SUCCESS;
}

auto delete_tree(HKEY root, const std::wstring &subkey) -> void {
  HKEY key = nullptr;
  if (RegOpenKeyExW(root, subkey.c_str(), 0, KEY_ALL_ACCESS, &key) == ERROR_SUCCESS) {
    RegCloseKey(key);
    SHDeleteKeyW(root, subkey.c_str());
  }
}

} // namespace

AZSHEXT_API auto context_menu_clsid() noexcept -> const CLSID & { return kContextMenuClsid; }

} // namespace az::shell

using az::shell::context_menu_clsid;

extern "C" BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID reserved) {
  (void)reserved;
  if (reason == DLL_PROCESS_ATTACH) {
    az::shell::g_module = instance;
    DisableThreadLibraryCalls(instance);
  }
  return TRUE;
}

STDAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void **out) {
  if (out == nullptr) {
    return E_POINTER;
  }
  *out = nullptr;
  if (!IsEqualCLSID(clsid, context_menu_clsid())) {
    return CLASS_E_CLASSNOTAVAILABLE;
  }
  static az::shell::Factory factory;
  return factory.QueryInterface(riid, out);
}

STDAPI DllCanUnloadNow() {
  return az::shell::g_object_count == 0 ? S_OK : S_FALSE;
}

STDAPI DllRegisterServer() {
  const std::wstring module = az::shell::module_path();
  if (module.empty()) {
    return E_UNEXPECTED;
  }
  const std::wstring clsid = az::shell::clsid_string();
  const std::wstring clsid_key = L"Software\\Classes\\CLSID\\" + clsid;
  if (!az::shell::register_key(HKEY_LOCAL_MACHINE, clsid_key, L"AuroraZip shell extension") ||
      !az::shell::register_key(HKEY_LOCAL_MACHINE, clsid_key + L"\\InprocServer32", module)) {
    return E_ACCESSDENIED;
  }
  const std::wstring threading = clsid_key + L"\\InprocServer32";
  HKEY key = nullptr;
  if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, threading.c_str(), 0, KEY_WRITE, &key) != ERROR_SUCCESS) {
    return E_ACCESSDENIED;
  }
  const wchar_t model[] = L"Apartment";
  RegSetValueExW(key, L"ThreadingModel", 0, REG_SZ, reinterpret_cast<const BYTE *>(model),
                 sizeof(model));
  RegCloseKey(key);

  const std::wstring handler = L"Software\\Classes\\*\\shellex\\ContextMenuHandlers\\AuroraZip";
  const std::wstring directory = L"Software\\Classes\\Directory\\shellex\\ContextMenuHandlers\\AuroraZip";
  if (!az::shell::register_key(HKEY_LOCAL_MACHINE, handler, clsid) ||
      !az::shell::register_key(HKEY_LOCAL_MACHINE, directory, clsid)) {
    return E_ACCESSDENIED;
  }
  return S_OK;
}

STDAPI DllUnregisterServer() {
  const std::wstring clsid = az::shell::clsid_string();
  az::shell::delete_tree(HKEY_LOCAL_MACHINE, L"Software\\Classes\\CLSID\\" + clsid);
  az::shell::delete_tree(HKEY_LOCAL_MACHINE,
                         L"Software\\Classes\\*\\shellex\\ContextMenuHandlers\\AuroraZip");
  az::shell::delete_tree(HKEY_LOCAL_MACHINE,
                         L"Software\\Classes\\Directory\\shellex\\ContextMenuHandlers\\AuroraZip");
  return S_OK;
}
