/// @file tests/utest_shell_com.cpp
/// @brief azshext.dll COM skeleton smoke test (TASK.md T6.1).
///
/// Loads the DLL by path, asks its class factory for IContextMenu3, builds a
/// dummy HMENU and checks the seven commands + one canonical verb. Nothing is
/// registered and no task is executed.

#include <windows.h>
#include <shlobj.h>
#include <shlwapi.h>

#include <iostream>
#include <iterator>
#include <string>

#include "az/shell/azshext.h"

namespace {

int failures = 0;

void expect(bool condition, const char *what) {
  if (!condition) {
    std::cerr << "FAIL: " << what << '\n';
    ++failures;
  }
}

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
    expect(SUCCEEDED(inserted) && HRESULT_CODE(inserted) == 7,
           "seven commands are offered");
    expect(GetMenuItemCount(root) == 1, "one top-level AuroraZip submenu");
    wchar_t verb[64] = {};
    expect(SUCCEEDED(menu->GetCommandString(0, GCS_VERBW, nullptr,
                                            reinterpret_cast<LPSTR>(verb),
                                            sizeof(verb))) &&
               std::wstring{verb} == L"AuroraZip.ExtractHere",
           "the first canonical verb is stable");
    menu->Release();
    DestroyMenu(root);
  }
  if (factory != nullptr) {
    factory->Release();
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
