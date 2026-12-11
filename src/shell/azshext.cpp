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
#include <shobjidl.h>
#include <windows.h>

#include <algorithm>
#include <cstring>
#include <new>
#include <string>
#include <vector>

namespace az::shell {
namespace {

constexpr CLSID kContextMenuClsid{
    0xD1F7B1A4, 0x6C2E, 0x4E5B, {0x9B, 0x1A, 0x1C, 0x4E, 0x6F, 0x5D, 0x3A, 0x72}};

/// Windows 11 top-level command (IExplorerCommand). Separate CLSID from the
/// classic IContextMenu3 handler so both can be registered at the same time.
constexpr CLSID kExplorerCommandClsid{
    0xD1F7B1A5, 0x6C2E, 0x4E5B, {0x9B, 0x1A, 0x1C, 0x4E, 0x6F, 0x5D, 0x3A, 0x72}};

/// Canonical names for the eight child commands. The last byte carries the index.
constexpr GUID kChildCommandGuids[8] = {
    {0xD1F7B1B0, 0x6C2E, 0x4E5B, {0x9B, 0x1A, 0x1C, 0x4E, 0x6F, 0x5D, 0x3A, 0x70}},
    {0xD1F7B1B1, 0x6C2E, 0x4E5B, {0x9B, 0x1A, 0x1C, 0x4E, 0x6F, 0x5D, 0x3A, 0x71}},
    {0xD1F7B1B2, 0x6C2E, 0x4E5B, {0x9B, 0x1A, 0x1C, 0x4E, 0x6F, 0x5D, 0x3A, 0x72}},
    {0xD1F7B1B3, 0x6C2E, 0x4E5B, {0x9B, 0x1A, 0x1C, 0x4E, 0x6F, 0x5D, 0x3A, 0x73}},
    {0xD1F7B1B4, 0x6C2E, 0x4E5B, {0x9B, 0x1A, 0x1C, 0x4E, 0x6F, 0x5D, 0x3A, 0x74}},
    {0xD1F7B1B5, 0x6C2E, 0x4E5B, {0x9B, 0x1A, 0x1C, 0x4E, 0x6F, 0x5D, 0x3A, 0x75}},
    {0xD1F7B1B6, 0x6C2E, 0x4E5B, {0x9B, 0x1A, 0x1C, 0x4E, 0x6F, 0x5D, 0x3A, 0x76}},
    {0xD1F7B1B7, 0x6C2E, 0x4E5B, {0x9B, 0x1A, 0x1C, 0x4E, 0x6F, 0x5D, 0x3A, 0x77}},
};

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

auto clsid_string_for(const CLSID &clsid) -> std::wstring {
  wchar_t buffer[64] = {};
  StringFromGUID2(clsid, buffer, static_cast<int>(std::size(buffer)));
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

/// @brief Duplicate a string with the COM allocator (caller owns it).
auto co_string(const wchar_t *text) -> LPWSTR {
  if (text == nullptr) {
    return nullptr;
  }
  const std::size_t bytes = (wcslen(text) + 1) * sizeof(wchar_t);
  auto *copy = static_cast<LPWSTR>(CoTaskMemAlloc(bytes));
  if (copy != nullptr) {
    memcpy(copy, text, bytes);
  }
  return copy;
}

/// @brief Read every file-system path from a shell item array.
auto item_paths(IShellItemArray *items, std::vector<std::string> &out) -> bool {
  if (items == nullptr) {
    return false;
  }
  DWORD count = 0;
  if (FAILED(items->GetCount(&count))) {
    return false;
  }
  out.reserve(count);
  for (DWORD i = 0; i < count; ++i) {
    IShellItem *item = nullptr;
    if (FAILED(items->GetItemAt(i, &item)) || item == nullptr) {
      continue;
    }
    PWSTR name = nullptr;
    if (FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &name)) || name == nullptr) {
      if (FAILED(item->GetDisplayName(SIGDN_DESKTOPABSOLUTEPARSING, &name)) || name == nullptr) {
        item->Release();
        continue;
      }
    }
    out.push_back(to_utf8(name));
    CoTaskMemFree(name);
    item->Release();
  }
  return !out.empty();
}

/// @brief Whether a path names an archive this build can open.
auto is_archive_path(const std::string &path) -> bool {
  const std::wstring wide = utf8_to_wide(path);
  const wchar_t *extension = PathFindExtensionW(wide.c_str());
  if (extension == nullptr || *extension == L'\0') {
    return false;
  }
  static const wchar_t *const kExtensions[] = {
      L".zip", L".7z",  L".rar", L".tar", L".gz",  L".tgz", L".bz2", L".tbz2",
      L".xz",  L".txz", L".lzma", L".cab", L".iso", L".wim", L".chm", L".rpm",
      L".deb", L".ar",  L".cpio", L".zst",
  };
  for (const wchar_t *candidate : kExtensions) {
    if (_wcsicmp(extension, candidate) == 0) {
      return true;
    }
  }
  return false;
}

auto is_directory_path(const std::string &path) -> bool {
  const std::wstring wide = utf8_to_wide(path);
  const DWORD attributes = GetFileAttributesW(wide.c_str());
  return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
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

class ExplorerCommand final : public IExplorerCommand {
  public:
    ExplorerCommand(bool root, UINT child) : root_(root), child_(child) {
      InterlockedIncrement(&g_object_count);
    }
    ExplorerCommand(const ExplorerCommand &) = delete;
    auto operator=(const ExplorerCommand &) -> ExplorerCommand & = delete;

    auto QueryInterface(REFIID riid, void **out) -> HRESULT override {
      if (out == nullptr) {
        return E_POINTER;
      }
      *out = nullptr;
      if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IExplorerCommand)) {
        *out = static_cast<IExplorerCommand *>(this);
        AddRef();
        return S_OK;
      }
      return E_NOINTERFACE;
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

    auto GetTitle(IShellItemArray *, LPWSTR *name) -> HRESULT override {
      if (name == nullptr) {
        return E_POINTER;
      }
      *name = co_string(root_ ? L"AuroraZip" : kLabels[child_]);
      return *name == nullptr ? E_OUTOFMEMORY : S_OK;
    }

    auto GetIcon(IShellItemArray *, LPWSTR *icon) -> HRESULT override {
      if (icon == nullptr) {
        return E_POINTER;
      }
      const std::wstring module = module_path();
      *icon = co_string(module.c_str());
      return *icon == nullptr ? E_OUTOFMEMORY : S_OK;
    }

    auto GetToolTip(IShellItemArray *, LPWSTR *tip) -> HRESULT override {
      if (tip == nullptr) {
        return E_POINTER;
      }
      *tip = co_string(root_ ? L"AuroraZip archive tools" : kHelp[child_]);
      return *tip == nullptr ? E_OUTOFMEMORY : S_OK;
    }

    auto GetCanonicalName(GUID *guid) -> HRESULT override {
      if (guid == nullptr) {
        return E_POINTER;
      }
      *guid = root_ ? kExplorerCommandClsid : kChildCommandGuids[child_];
      return S_OK;
    }

    auto GetState(IShellItemArray *items, BOOL, EXPCMDSTATE *state) -> HRESULT override {
      if (state == nullptr) {
        return E_POINTER;
      }
      std::vector<std::string> paths;
      if (!item_paths(items, paths) || paths.empty()) {
        *state = ECS_HIDDEN;
        return S_OK;
      }
      if (root_) {
        *state = ECS_ENABLED;
        return S_OK;
      }
      bool applicable = true;
      switch (child_) {
      case 0:
      case 1:
      case 2:
        applicable = std::all_of(paths.begin(), paths.end(), is_archive_path);
        break;
      case 3:
      case 7:
        applicable = paths.size() == 1 && is_archive_path(paths.front());
        break;
      case 4:
      case 5:
        // Compressing an existing archive is legal (re-archive), so no filter.
        applicable = true;
        break;
      case 6:
        applicable = true;
        break;
      default:
        applicable = false;
        break;
      }
      // `is_directory_path` is deliberately consulted for the list/test verbs:
      // a folder is not an archive even when its name ends in `.zip`.
      if ((child_ == 3 || child_ == 7) && applicable && is_directory_path(paths.front())) {
        applicable = false;
      }
      *state = applicable ? ECS_ENABLED : ECS_HIDDEN;
      return S_OK;
    }

    auto Invoke(IShellItemArray *items, IBindCtx *) -> HRESULT override {
      if (root_) {
        return S_OK;  // the root only opens the submenu
      }
      std::vector<std::string> paths;
      if (!item_paths(items, paths) || paths.empty()) {
        return E_FAIL;
      }
      if (child_ == static_cast<UINT>(az::shell::MenuCommand::ListAndPreview)) {
        return launch_gui_open(paths.front()) ? S_OK : E_FAIL;
      }
      const az::JobSpec job =
          az::shell::build_job(static_cast<az::shell::MenuCommand>(child_), paths);
      return launch_gui_job(job_json(job)) ? S_OK : E_FAIL;
    }

    auto GetFlags(EXPCMDFLAGS *flags) -> HRESULT override {
      if (flags == nullptr) {
        return E_POINTER;
      }
      *flags = root_ ? ECF_HASSUBCOMMANDS : static_cast<EXPCMDFLAGS>(0);
      return S_OK;
    }

    auto EnumSubCommands(IEnumExplorerCommand **out) -> HRESULT override;

  private:
    ~ExplorerCommand() { InterlockedDecrement(&g_object_count); }

    LONG refs_ = 1;
    bool root_ = true;
    UINT child_ = 0;
};

/// @brief Enumerates the eight child commands of the root Explorer command.
class ExplorerCommandEnum final : public IEnumExplorerCommand {
  public:
    explicit ExplorerCommandEnum(UINT index) : index_(index) {
      InterlockedIncrement(&g_object_count);
    }
    ExplorerCommandEnum(const ExplorerCommandEnum &) = delete;
    auto operator=(const ExplorerCommandEnum &) -> ExplorerCommandEnum & = delete;

    auto QueryInterface(REFIID riid, void **out) -> HRESULT override {
      if (out == nullptr) {
        return E_POINTER;
      }
      *out = nullptr;
      if (IsEqualIID(riid, IID_IUnknown) || IsEqualIID(riid, IID_IEnumExplorerCommand)) {
        *out = static_cast<IEnumExplorerCommand *>(this);
        AddRef();
        return S_OK;
      }
      return E_NOINTERFACE;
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

    auto Next(ULONG count, IExplorerCommand **items, ULONG *fetched) -> HRESULT override {
      if (items == nullptr) {
        return E_POINTER;
      }
      ULONG written = 0;
      while (written < count && index_ < kCommandCount) {
        auto *command = new (std::nothrow) ExplorerCommand(false, index_);
        if (command == nullptr) {
          if (fetched != nullptr) {
            *fetched = written;
          }
          return E_OUTOFMEMORY;
        }
        items[written] = command;
        ++written;
        ++index_;
      }
      if (fetched != nullptr) {
        *fetched = written;
      }
      return written == count ? S_OK : S_FALSE;
    }

    auto Skip(ULONG count) -> HRESULT override {
      index_ = std::min<UINT>(kCommandCount, index_ + count);
      return index_ < kCommandCount ? S_OK : S_FALSE;
    }

    auto Reset() -> HRESULT override {
      index_ = 0;
      return S_OK;
    }

    auto Clone(IEnumExplorerCommand **out) -> HRESULT override {
      if (out == nullptr) {
        return E_POINTER;
      }
      auto *copy = new (std::nothrow) ExplorerCommandEnum(index_);
      if (copy == nullptr) {
        return E_OUTOFMEMORY;
      }
      *out = copy;
      return S_OK;
    }

  private:
    ~ExplorerCommandEnum() { InterlockedDecrement(&g_object_count); }

    LONG refs_ = 1;
    UINT index_ = 0;
};

auto ExplorerCommand::EnumSubCommands(IEnumExplorerCommand **out) -> HRESULT {
  if (out == nullptr) {
    return E_POINTER;
  }
  *out = nullptr;
  if (!root_) {
    return E_NOTIMPL;
  }
  auto *commands = new (std::nothrow) ExplorerCommandEnum(0);
  if (commands == nullptr) {
    return E_OUTOFMEMORY;
  }
  *out = commands;
  return S_OK;
}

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

class ExplorerCommandFactory final : public IClassFactory {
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
      auto *command = new (std::nothrow) ExplorerCommand(true, 0);
      if (command == nullptr) {
        return E_OUTOFMEMORY;
      }
      const HRESULT hr = command->QueryInterface(riid, out);
      command->Release();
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

auto register_value(HKEY root, const std::wstring &subkey, const std::wstring &name,
                    const std::wstring &value) -> bool {
  HKEY key = nullptr;
  if (RegCreateKeyExW(root, subkey.c_str(), 0, nullptr, 0, KEY_WRITE, nullptr, &key, nullptr) !=
      ERROR_SUCCESS) {
    return false;
  }
  const HRESULT hr = RegSetValueExW(key, name.c_str(), 0, REG_SZ,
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

AZSHEXT_API auto explorer_command_clsid() noexcept -> const CLSID & {
  return kExplorerCommandClsid;
}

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
  if (IsEqualCLSID(clsid, context_menu_clsid())) {
    static az::shell::Factory factory;
    return factory.QueryInterface(riid, out);
  }
  if (IsEqualCLSID(clsid, az::shell::explorer_command_clsid())) {
    static az::shell::ExplorerCommandFactory factory;
    return factory.QueryInterface(riid, out);
  }
  return CLASS_E_CLASSNOTAVAILABLE;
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

  // Windows 11 top-level command. Classic `IExplorerCommand` handlers are still
  // discovered through `ExplorerCommandHandler`; a sparse package is only needed
  // for Store distribution, not for this per-machine MSI registration.
  const std::wstring explorer_clsid = az::shell::clsid_string_for(az::shell::explorer_command_clsid());
  const std::wstring explorer_key = L"Software\\Classes\\CLSID\\" + explorer_clsid;
  if (!az::shell::register_key(HKEY_LOCAL_MACHINE, explorer_key,
                               L"AuroraZip Explorer command") ||
      !az::shell::register_key(HKEY_LOCAL_MACHINE, explorer_key + L"\\InprocServer32", module) ||
      !az::shell::register_value(HKEY_LOCAL_MACHINE, explorer_key + L"\\InprocServer32",
                                 L"ThreadingModel", L"Apartment")) {
    return E_ACCESSDENIED;
  }
  const wchar_t *const command_keys[] = {
      L"Software\\Classes\\*\\shell\\AuroraZip",
      L"Software\\Classes\\Directory\\shell\\AuroraZip",
      L"Software\\Classes\\Directory\\Background\\shell\\AuroraZip",
  };
  for (const wchar_t *key : command_keys) {
    if (!az::shell::register_key(HKEY_LOCAL_MACHINE, key, L"AuroraZip") ||
        !az::shell::register_value(HKEY_LOCAL_MACHINE, key, L"MUIVerb", L"AuroraZip") ||
        !az::shell::register_value(HKEY_LOCAL_MACHINE, key, L"Icon", module) ||
        !az::shell::register_value(HKEY_LOCAL_MACHINE, key, L"ExplorerCommandHandler",
                                   explorer_clsid) ||
        !az::shell::register_value(HKEY_LOCAL_MACHINE, key, L"MultiSelectModel", L"Player")) {
      return E_ACCESSDENIED;
    }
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
  const std::wstring explorer_clsid =
      az::shell::clsid_string_for(az::shell::explorer_command_clsid());
  az::shell::delete_tree(HKEY_LOCAL_MACHINE, L"Software\\Classes\\CLSID\\" + explorer_clsid);
  az::shell::delete_tree(HKEY_LOCAL_MACHINE, L"Software\\Classes\\*\\shell\\AuroraZip");
  az::shell::delete_tree(HKEY_LOCAL_MACHINE, L"Software\\Classes\\Directory\\shell\\AuroraZip");
  az::shell::delete_tree(HKEY_LOCAL_MACHINE,
                         L"Software\\Classes\\Directory\\Background\\shell\\AuroraZip");
  return S_OK;
}
