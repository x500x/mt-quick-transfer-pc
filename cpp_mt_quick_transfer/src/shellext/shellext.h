#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>

// {8F5C4E2A-9B31-4D7E-A6C2-3E1F9B40D521}
static constexpr CLSID CLSID_MTQuickTransferMenu = {
    0x8f5c4e2a, 0x9b31, 0x4d7e, { 0xa6, 0xc2, 0x3e, 0x1f, 0x9b, 0x40, 0xd5, 0x21 }
};

static constexpr const wchar_t* kShellExtClsidStr = L"{8F5C4E2A-9B31-4D7E-A6C2-3E1F9B40D521}";
static constexpr const wchar_t* kIpcPipeName      = L"\\\\.\\pipe\\MTQuickTransfer_IPC_v1";
static constexpr const wchar_t* kRegAppSubkey     = L"Software\\MTQuickTransfer";
