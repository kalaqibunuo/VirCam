#pragma once
#include <cstdint>
#include <string>

#include <windows.h>
#include <objbase.h> // before <ks.h>: ks.h turns GUID_NULL into a macro that breaks these declarations
#include <cguid.h>
#include <initguid.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfvirtualcamera.h>
#include <cguid.h> // before <ks.h>: ks.h turns GUID_NULL into a macro and breaks cguid.h's declaration
#include <ks.h>
#include <ksproxy.h>
#include <ksmedia.h>
#include <wrl/client.h>
#include <wrl/implements.h>
#include <wrl/module.h>

namespace vircam {

// Logs to %ProgramData%\VirCam\logs\source-<pid>.log (and OutputDebugString): the source runs inside
// other processes, including the Frame Server service, so this is the only way to see what it does.
void SourceLog(const char* format, ...);

// Evaluates `expr` and returns its HRESULT when it failed.
#define VC_HR(expr)                          \
    do {                                     \
        HRESULT _vcHr = (expr);              \
        if (FAILED(_vcHr)) {                 \
            return _vcHr;                    \
        }                                    \
    } while (0)

// Like VC_HR, but records the failing step in the source log first.
#define VC_HR_LOG(expr, what)                                \
    do {                                                     \
        HRESULT _vcHr = (expr);                              \
        if (FAILED(_vcHr)) {                                 \
            SourceLog("%s failed hr=0x%08X", what, _vcHr);   \
            return _vcHr;                                    \
        }                                                    \
    } while (0)

} // namespace vircam
