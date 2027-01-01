#pragma once
#include <guiddef.h>

// CLSID of the MF media source DLL (vircam_source.dll). The DLL's DllRegisterServer registers it under
// HKLM\Software\Classes\CLSID\{...}\InprocServer32, and the host passes it to MFCreateVirtualCamera.
// {AFB7BE9E-291A-413F-89E4-E694EE43B289}
constexpr GUID kVirCamSourceClsid = {
    0xAFB7BE9E, 0x291A, 0x413F, {0x89, 0xE4, 0xE6, 0x94, 0xEE, 0x43, 0xB2, 0x89}};
constexpr wchar_t kVirCamSourceClsidString[] = L"{AFB7BE9E-291A-413F-89E4-E694EE43B289}";
