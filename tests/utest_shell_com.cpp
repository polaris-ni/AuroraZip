/// @file tests/utest_shell_com.cpp
/// @brief azshext.dll COM skeleton smoke test (TASK.md T6.1).
///
/// Loads the DLL by path, asks its class factory for IContextMenu3, builds a
/// dummy HMENU and checks the eight commands, one canonical verb and a 500-item
/// selection. Nothing is registered and no task is executed.

#include <windows.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <shobjidl.h>

#include <chrono>
#include <cstring>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#include "az/shell/azshext.h"

namespace {

int failures = 0;

void expect(bool condition, const char *what) {
  if (!condition) {
    std::cerr << "FAIL: " << what << '\n';
    ++failures;
  }
}

/// @brief IDataObject carrying one CF_HDROP with @p count fake archive paths.
class FakeDrop final : public IDataObject {
public:
  explicit FakeDrop(unsigned count) {
    const DWORD bytes = static_cast<DWORD>(sizeof(DROPFILES) +
                                          (count + 2) * (MAX_PATH + 1) * sizeof(wchar_t));
    drop_ = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    auto *header = static_cast<DROPFILES *>(GlobalLock(drop_));
    header->pFiles = sizeof(DROPFILES);
    header->fWide = TRUE;
    auto *text = reinterpret_cast<wchar_t *>(reinterpret_cast<char *>(header) + sizeof(DROPFILES));
    for (unsigned i = 0; i < count; ++i) {
      swprintf(text, MAX_PATH + 1, L"C:\\fake\\archive%03u.zip", i);
      text += wcslen(text) + 1;
    }
    GlobalUnlock(drop_);
  }
  ~FakeDrop() { GlobalFree(drop_); }

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override {
    if (out == nullptr) {
      return E_POINTER;
    }
    if (riid == IID_IUnknown || riid == IID_IDataObject) {
      *out = this;
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG left = --refs_;
    if (left == 0) {
      delete this;
    }
    return left;
  }
  HRESULT STDMETHODCALLTYPE GetData(FORMATETC *format, STGMEDIUM *medium) override {
    if (format == nullptr || medium == nullptr || format->cfFormat != CF_HDROP) {
      return DV_E_FORMATETC;
    }
    const HGLOBAL copy = GlobalAlloc(GMEM_MOVEABLE, GlobalSize(drop_));
    if (copy == nullptr) {
      return E_OUTOFMEMORY;
    }
    void *src = GlobalLock(drop_);
    void *dst = GlobalLock(copy);
    memcpy(dst, src, GlobalSize(drop_));
    GlobalUnlock(drop_);
    GlobalUnlock(copy);
    medium->tymed = TYMED_HGLOBAL;
    medium->hGlobal = copy;
    medium->pUnkForRelease = nullptr;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetDataHere(FORMATETC *, STGMEDIUM *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE QueryGetData(FORMATETC *format) override {
    return format != nullptr && format->cfFormat == CF_HDROP ? S_OK : DV_E_FORMATETC;
  }
  HRESULT STDMETHODCALLTYPE GetCanonicalFormatEtc(FORMATETC *, FORMATETC *out) override {
    if (out != nullptr) {
      out->ptd = nullptr;
    }
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE SetData(FORMATETC *, STGMEDIUM *, BOOL) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE EnumFormatEtc(DWORD, IEnumFORMATETC **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE DAdvise(FORMATETC *, DWORD, IAdviseSink *, DWORD *) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE DUnadvise(DWORD) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE EnumDAdvise(IEnumSTATDATA **) override { return E_NOTIMPL; }

private:
  HGLOBAL drop_ = nullptr;
  ULONG refs_ = 1;
};

} // namespace

auto main() -> int {
  const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  expect(SUCCEEDED(com), "COM initialises");

  wchar_t dll_path[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, dll_path, static_cast<DWORD>(std::size(dll_path)));
  PathRemoveFileSpecW(dll_path);
  PathAppendW(dll_path, L"azshext.dll");
  HMODULE dll = LoadLibraryW(dll_path);
  expect(dll != nullptr, "azshext.dll loads");
  if (dll == nullptr) {
    return 1;
  }

  using GetClassObject = HRESULT(WINAPI *)(REFCLSID, REFIID, void **);
  using CanUnload = HRESULT(WINAPI *)();
  auto get_class = reinterpret_cast<GetClassObject>(
      GetProcAddress(dll, "DllGetClassObject"));
  auto can_unload = reinterpret_cast<CanUnload>(GetProcAddress(dll, "DllCanUnloadNow"));
  expect(get_class != nullptr && can_unload != nullptr, "both exports resolve");
  if (get_class == nullptr || can_unload == nullptr) {
    FreeLibrary(dll);
    CoUninitialize();
    return 1;
  }

  IClassFactory *factory = nullptr;
  const auto clsid = az::shell::context_menu_clsid();
  expect(SUCCEEDED(get_class(clsid, IID_IClassFactory,
                             reinterpret_cast<void **>(&factory))),
         "the context-menu CLSID has a class factory");

  IContextMenu3 *menu = nullptr;
  if (factory != nullptr) {
    expect(SUCCEEDED(factory->CreateInstance(
               nullptr, IID_IContextMenu3, reinterpret_cast<void **>(&menu))),
           "IContextMenu3 is created");
  }

  if (menu != nullptr) {
    HMENU root = CreatePopupMenu();
    const HRESULT inserted = menu->QueryContextMenu(root, 0, 1, 100, CMF_NORMAL);
    expect(SUCCEEDED(inserted) && HRESULT_CODE(inserted) == 8,
           "eight commands are offered");
    expect(GetMenuItemCount(root) == 1, "one top-level AuroraZip submenu");
    wchar_t verb[64] = {};
    expect(SUCCEEDED(menu->GetCommandString(0, GCS_VERBW, nullptr,
                                            reinterpret_cast<LPSTR>(verb),
                                            sizeof(verb))) &&
               std::wstring{verb} == L"AuroraZip.ExtractHere",
           "the first canonical verb is stable");
    expect(SUCCEEDED(menu->GetCommandString(3, GCS_VERBW, nullptr,
                                            reinterpret_cast<LPSTR>(verb),
                                            sizeof(verb))) &&
               std::wstring{verb} == L"AuroraZip.ListAndPreview",
           "list-and-preview keeps the documented slot");

    // FR-SHL-03: a 500-item selection must not make the menu query slow.
    IShellExtInit *init = nullptr;
    if (SUCCEEDED(menu->QueryInterface(IID_IShellExtInit,
                                       reinterpret_cast<void **>(&init))) &&
        init != nullptr) {
      FakeDrop drop(500);
      expect(SUCCEEDED(init->Initialize(nullptr, &drop, nullptr)),
             "500 selected paths are accepted");
      HMENU many = CreatePopupMenu();
      const auto started = std::chrono::steady_clock::now();
      const HRESULT bulk = menu->QueryContextMenu(many, 0, 1, 100, CMF_NORMAL);
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::steady_clock::now() - started)
                               .count();
      expect(SUCCEEDED(bulk) && HRESULT_CODE(bulk) == 8,
             "the menu still inserts eight commands");
      expect(elapsed < 250, "500-item menu query stays under 250 ms");
      DestroyMenu(many);
      init->Release();
    } else {
      expect(false, "IShellExtInit is exposed");
    }
    menu->Release();
    DestroyMenu(root);
  }

  // T6.3: the Windows 11 IExplorerCommand handler is a second, independently
  // creatable class with a root command and eight subcommands.
  IClassFactory *explorer_factory = nullptr;
  expect(SUCCEEDED(get_class(az::shell::explorer_command_clsid(), IID_IClassFactory,
                             reinterpret_cast<void **>(&explorer_factory))) &&
             explorer_factory != nullptr,
         "the ExplorerCommand CLSID has a class factory");
  IExplorerCommand *root_command = nullptr;
  if (explorer_factory != nullptr) {
    expect(SUCCEEDED(explorer_factory->CreateInstance(
               nullptr, IID_IExplorerCommand, reinterpret_cast<void **>(&root_command))) &&
               root_command != nullptr,
           "IExplorerCommand is created");
  }
  if (root_command != nullptr) {
    LPWSTR title = nullptr;
    expect(SUCCEEDED(root_command->GetTitle(nullptr, &title)) && title != nullptr &&
               std::wstring{title} == L"AuroraZip",
           "the root command is titled AuroraZip");
    CoTaskMemFree(title);

    EXPCMDFLAGS flags{};
    expect(SUCCEEDED(root_command->GetFlags(&flags)) && (flags & ECF_HASSUBCOMMANDS) != 0,
           "the root command advertises subcommands");

    EXPCMDSTATE state = ECS_ENABLED;
    expect(SUCCEEDED(root_command->GetState(nullptr, FALSE, &state)) && state == ECS_HIDDEN,
           "an empty selection hides the command");

    IEnumExplorerCommand *subs = nullptr;
    expect(SUCCEEDED(root_command->EnumSubCommands(&subs)) && subs != nullptr,
           "subcommands enumerate");
    if (subs != nullptr) {
      const wchar_t *const expected[] = {
          L"Extract here", L"Smart extract", L"Extract to \"<name>\\\"",
          L"List and preview", L"Compress to ZIP", L"Compress to 7z",
          L"Add to archive...", L"Test integrity",
      };
      GUID seen[8] = {};
      unsigned index = 0;
      for (; index < 8; ++index) {
        IExplorerCommand *child = nullptr;
        ULONG fetched = 0;
        if (subs->Next(1, &child, &fetched) != S_OK || fetched != 1 || child == nullptr) {
          break;
        }
        LPWSTR child_title = nullptr;
        expect(SUCCEEDED(child->GetTitle(nullptr, &child_title)) && child_title != nullptr &&
                   std::wstring{child_title} == expected[index],
               "each child keeps the documented label");
        CoTaskMemFree(child_title);
        GUID canonical{};
        expect(SUCCEEDED(child->GetCanonicalName(&canonical)),
               "each child has a canonical name");
        for (unsigned previous = 0; previous < index; ++previous) {
          expect(!IsEqualGUID(seen[previous], canonical),
                 "child canonical names are unique");
        }
        seen[index] = canonical;
        EXPCMDSTATE child_state = ECS_ENABLED;
        expect(SUCCEEDED(child->GetState(nullptr, FALSE, &child_state)) &&
                   child_state == ECS_HIDDEN,
               "a child hides on an empty selection");
        child->Release();
      }
      expect(index == 8, "eight subcommands are enumerated");
      ULONG extra = 1;
      IExplorerCommand *none = nullptr;
      expect(subs->Next(1, &none, &extra) == S_FALSE && extra == 0 && none == nullptr,
             "the enumerator ends cleanly");
      expect(SUCCEEDED(subs->Reset()), "the enumerator resets");
      IEnumExplorerCommand *clone = nullptr;
      expect(SUCCEEDED(subs->Clone(&clone)) && clone != nullptr,
             "the enumerator clones");
      if (clone != nullptr) {
        IExplorerCommand *first = nullptr;
        ULONG first_count = 0;
        expect(clone->Next(1, &first, &first_count) == S_OK && first_count == 1,
               "the clone starts at the same position");
        if (first != nullptr) {
          first->Release();
        }
        clone->Release();
      }
      subs->Release();
    }
    root_command->Release();
  }
  if (explorer_factory != nullptr) {
    explorer_factory->Release();
  }
  expect(can_unload() == S_OK, "no COM object is left alive");

  FreeLibrary(dll);
  if (SUCCEEDED(com)) {
    CoUninitialize();
  }
  if (failures != 0) {
    std::cerr << failures << " shell COM test(s) failed\n";
    return 1;
  }
  std::cout << "shell COM skeleton passed\n";
  return 0;
}
