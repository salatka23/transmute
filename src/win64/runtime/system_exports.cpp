#include "win64/runtime/runtime.hpp"
#include "win64/runtime/service_table.hpp"
#include "win64/runtime/shell_strings.hpp"
#include "win64/runtime/loopback.hpp"
#include "win64/runtime/resolver.hpp"
#include "win64/runtime/cert_store.hpp"
#include "win64/runtime/sspi.hpp"
#include "win64/runtime/interfaces.hpp"
#include "win64/runtime/http_client.hpp"
#include "win64/runtime/urls.hpp"
#include "win64/gui/theme.hpp"
#include "win64/gui/gdi_paths.hpp"
#include "win64/gui/gdi_extras.hpp"
#include "win64/gui/gdi_text.hpp"
#include "win64/gui/gdi_text_info.hpp"
#include "win64/gui/richedit_com.hpp"
#include "win64/gui/spooler.hpp"
#include "win64/gui/accessibility.hpp"
#include "win64/runtime/desktop_services.hpp"
#include "win64/runtime/fallback_services.hpp"
#include "win64/runtime/crt_math.hpp"
#include "win64/runtime/crt_strings.hpp"
#include "win64/runtime/crt_numbers.hpp"
#include "win64/runtime/crt_ctype.hpp"

#include <algorithm>

namespace transmute::win64 {
namespace {

using Name = std::string_view;

template<std::size_t N>
bool contains(const Name (&table)[N], Name name) {
    return std::ranges::find(table,name) != std::end(table);
}

// Several GUI DLLs share a single handle table. Ownership of an exported
// name is independent of which implementation eventually handles the call.
Name gui_module(Name name) {
    constexpr Name gdi[]{
        "GetDeviceCaps","CreateRectRgn","CreateRectRgnIndirect","CombineRgn","GetRgnBox","OffsetRgn",
        "PtInRegion","RectInRegion","GetClipRgn","SelectClipRgn","ExtSelectClipRgn","GetClipBox",
        "PtVisible","RectVisible","IntersectClipRect","ExcludeClipRect","EnumFontFamiliesExW",
        "CreateFontW","CreateFontA","CreateFontIndirectW","CreateFontIndirectA","GetStockObject",
        "SetTextAlign","GetTextAlign","MoveToEx","GetCurrentPositionEx","SetROP2","GetROP2",
        "CreateCompatibleDC","DeleteDC","SetStretchBltMode","SelectObject","SaveDC","RestoreDC",
        "GetTextMetricsA","GetTextMetricsW","GetTextExtentPointW","GetTextExtentPointA",
        "GetTextExtentPoint32A","GetTextExtentPoint32W","GetTextExtentExPointW","GetTextExtentExPointA",
        "CreatePen","GetObjectW","GetObjectA","CreateSolidBrush","DeleteObject","GetPixel","SetPixel",
        "SetTextColor","SetBkMode","SetBkColor","TextOutW","TextOutA","ExtTextOutW","ExtTextOutA",
        "CreateCompatibleBitmap","CreateBitmap","CreateDIBSection","GetDIBits","SetDIBits",
        "LineTo","Polyline","PolylineTo","Polygon","Rectangle","RoundRect","Ellipse","SetWindowOrgEx",
        "OffsetWindowOrgEx","GetWindowOrgEx","SetViewportOrgEx","OffsetViewportOrgEx","GetViewportOrgEx",
        "DPtoLP","LPtoDP","SetPolyFillMode","GetPolyFillMode","SetDCPenColor","GetDCPenColor",
        "SetDCBrushColor","GetDCBrushColor",
        "GdiAlphaBlend","BitBlt","StretchBlt","PatBlt","StretchDIBits","GdiFlush",
        "GetTextColor","GetBkColor","GetBkMode","GetStretchBltMode","SetMapMode","GetMapMode",
        "SetWindowExtEx","GetWindowExtEx","SetViewportExtEx","GetViewportExtEx","ScaleWindowExtEx",
        "ScaleViewportExtEx","GetCurrentObject","GetTextFaceW","GetTextFaceA","GetLayout","SetLayout",
        "GetGraphicsMode","SetGraphicsMode","GetTextCharacterExtra","SetTextCharacterExtra",
        "GetRandomRgn","OffsetClipRgn","GetDCOrgEx","GetNearestColor",
        "CreateHatchBrush","CreatePatternBrush","CreateDIBPatternBrushPt","CreateDIBPatternBrush","CreateBrushIndirect","SetMetaRgn","GetMetaRgn",
        "SetBrushOrgEx","GetBrushOrgEx","UnrealizeObject","GetObjectType",
        "CreateEllipticRgn","CreateEllipticRgnIndirect","CreateRoundRectRgn","CreatePolygonRgn",
        "CreatePolyPolygonRgn","SetRectRgn","EqualRgn","GetRegionData","ExtCreateRegion","FillRgn",
        "PaintRgn","FrameRgn","InvertRgn",
        "CreateDCW","CreateDCA","CreateICW","CreateICA","GetICMProfileW","GetICMProfileA","SetICMMode","EnumICMProfilesW","EnumICMProfilesA",
        "CreatePalette","CreateHalftonePalette",
        "GetPaletteEntries","SetPaletteEntries","AnimatePalette","ResizePalette","GetNearestPaletteIndex",
        "SelectPalette","RealizePalette","GetSystemPaletteEntries","GetSystemPaletteUse","SetSystemPaletteUse",
        "UpdateColors","StartDocW","StartDocA","EndDoc","StartPage","EndPage","AbortDoc","SetAbortProc",
        "Escape","ExtEscape",
        "GetCharWidthW","GetCharWidthA","GetCharWidth32W","GetCharWidth32A","GetCharWidthFloatW",
        "GetCharWidthFloatA","GetCharABCWidthsW","GetCharABCWidthsA","GetCharABCWidthsFloatW",
        "GetCharABCWidthsFloatA","GetCharABCWidthsI","GetCharWidthI","GetGlyphOutlineW","GetGlyphOutlineA",
        "GetOutlineTextMetricsW","GetOutlineTextMetricsA","GetFontData","GetCharacterPlacementW",
        "GetWorldTransform","SetWorldTransform","ModifyWorldTransform","PlgBlt","GetTransform","SetVirtualResolution","CreateDiscardableBitmap",
        "EnumFontFamiliesW","EnumFontFamiliesA","EnumFontFamiliesExA","TranslateCharsetInfo",
        "AddFontResourceExW","AddFontResourceExA","AddFontResourceW","AddFontResourceA",
        "RemoveFontResourceExW","RemoveFontResourceExA","RemoveFontResourceW","RemoveFontResourceA",
        "AddFontMemResourceEx","RemoveFontMemResourceEx",
        "GetBitmapBits","SetBitmapBits","CreateBitmapIndirect","GetDIBColorTable","SetDIBColorTable",
        "CreateDIBitmap","MaskBlt","GdiGradientFill","GdiTransparentBlt",
        "Arc","ArcTo","Chord","Pie","PolyBezier","PolyBezierTo","PolyPolygon","PolyPolyline","PolyDraw","AngleArc","SetMiterLimit","GetMiterLimit",
        "SetArcDirection","GetArcDirection","CreatePenIndirect","ExtCreatePen","GetDeviceGammaRamp",
        "SetDeviceGammaRamp","ExtFloodFill","FloodFill","SetDIBitsToDevice",
        "CreateEnhMetaFileW","CreateEnhMetaFileA","CloseEnhMetaFile","DeleteEnhMetaFile",
        "GetEnhMetaFileHeader","GetEnhMetaFileBits","SetEnhMetaFileBits","GetEnhMetaFileDescriptionW",
        "GetEnhMetaFileDescriptionA","GetEnhMetaFilePaletteEntries","CopyEnhMetaFileW","CopyEnhMetaFileA",
        "GetEnhMetaFileW","GetEnhMetaFileA","PlayEnhMetaFile","EnumEnhMetaFile","PlayEnhMetaFileRecord",
        "GetWinMetaFileBits","SetWinMetaFileBits","CreateMetaFileW","CreateMetaFileA","CloseMetaFile",
        "DeleteMetaFile","GetMetaFileBitsEx","SetMetaFileBitsEx","CopyMetaFileW","CopyMetaFileA",
        "PlayMetaFile","GetMetaFileW","GetMetaFileA"
    };
    constexpr Name controls[]{
        "InitCommonControls","InitCommonControlsEx","CreateToolbarEx","ImageList_LoadImageA","ImageList_LoadImageW","TaskDialog","TaskDialogIndirect",
        "CreateStatusWindowW","CreateStatusWindowA","CreateUpDownControl",
        "SetWindowSubclass","GetWindowSubclass","RemoveWindowSubclass","DefSubclassProc",
        "LoadIconMetric","LoadIconWithScaleDown","_TrackMouseEvent",
        "CreatePropertySheetPageW","CreatePropertySheetPageA","DestroyPropertySheetPage","PropertySheetW","PropertySheetA"
    };
    constexpr Name dialogs[]{
        "GetOpenFileNameA","GetOpenFileNameW","GetSaveFileNameA","GetSaveFileNameW","CommDlgExtendedError",
        "PrintDlgW","PrintDlgA","PrintDlgExW","PrintDlgExA","PageSetupDlgW","PageSetupDlgA",
        "ChooseColorW","ChooseColorA","ChooseFontW","ChooseFontA","FindTextW","FindTextA",
        "ReplaceTextW","ReplaceTextA"
    };
    if (contains(dialogs,name)) return "comdlg32.dll";
    if (spooler::supports(name)) return "winspool.drv";
    if (accessibility::supports(name)) return "oleacc.dll";
    if (contains(gdi,name) || gdi::paths::supports(name) || gdi::text_info::supports(name) ||
        gdi::text_query(name) ||
        gdi::extras::supports(name))
        return "gdi32.dll";
    if (contains(controls,name) || name.starts_with("ImageList_")) return "comctl32.dll";
    if (name.starts_with("Imm")) return "imm32.dll";
    if (name.starts_with("Dwm")) return "dwmapi.dll";
    if ((theme::supports(name) && name != "SetLayeredWindowAttributes") ||
        name == "IsThemeActive" || name == "IsAppThemed") return "uxtheme.dll";
    if (name == "AlphaBlend" || name == "GradientFill" || name == "TransparentBlt") return "msimg32.dll";
    return "user32.dll";
}

} // namespace

bool Runtime::system_export(Name library, Name name) {
    // Only KernelBase (api-ms-win-core-synch-l1-2-0) exports the address
    // waits. Programs probe kernel32 for them and must see them missing.
    if (library == "kernel32.dll" && name.starts_with("W") &&
        (name == "WaitOnAddress" || name == "WakeByAddressAll" || name == "WakeByAddressSingle"))
        return false;
    if (library == "ddrawex.dll") return name == "DllGetClassObject";
    if (CoreOps::find(library,name)) return true;
    if (compat_export(library,name) || profile_export(library,name) || shell_exec_export(library,name) ||
        fiber_export(library,name) || security_export(library,name) || winrt_export(library,name) ||
        nt_string_export(library,name) || kernel_core_export(library,name) || shlwapi_text_export(library,name) ||
        kernel_extra_export(library,name) || system_extra_export(library,name) || app_export(library,name) ||
        loader_export(library,name) || nt_thread_export(library,name) ||
        fallback_services::exported(library,name)) return true;
    if (crt_extra_export(library,name)) return true;
    if (cxx_support_export(library,name)) return true;
    if (auto owner=Gl::owner(name); !owner.empty()) return Gl::exported(library,name);
    if (Media::exported(library,name)) return true;
    if (Devices::owns(library)) return Devices::exported(library,name);
    if (auto owner=DesktopServices::owner(name); !owner.empty()) return library==owner;
    if (library=="mscoree.dll") return name=="_CorExeMain" || name=="_CorDllMain";
    if (library=="vulkan-1.dll") return Vulkan::exports(name);
    if (library=="d3dcompiler_47.dll") return D3DCompiler::exports(name);
    if (library=="shfolder.dll") return name=="SHGetFolderPathW" || name=="SHGetFolderPathA";
    const bool kernel = library == "kernel32.dll" || library == "kernelbase.dll";
    const bool crt = library == "msvcrt.dll" || library == "msvcr120.dll" || library == "ucrtbase.dll";
    // x64 kernel32 forwards __chkstk to ntdll. Compilers that link against
    // the system import libraries call it for frames larger than a page.
    if (name == "__chkstk") return kernel || library == "ntdll.dll";
    if (name.starts_with("__stdio_common_")) return library=="ucrtbase.dll" && Streams::supports(name);
    if (crt && (name=="srand" || name=="rand")) return true;
    // msvcrt's swprintf is the legacy form without a count; ucrtbase has
    // only the __stdio_common entry point behind its inline swprintf.
    if (name=="swprintf" || name=="vswprintf") return library=="msvcrt.dll";
    if (library=="msvcrt.dll") {
        constexpr Name rtti[]{"??1type_info@@UEAA@XZ","?name@type_info@@QEBAPEBDXZ",
            "?raw_name@type_info@@QEBAPEBDXZ","?before@type_info@@QEBAHAEBV1@@Z",
            "??8type_info@@QEBAHAEBV0@@Z","??9type_info@@QEBAHAEBV0@@Z"};
        if (contains(rtti,name)) return true;
    }
    if (crt && (name=="_setjmp" || name=="_setjmpex" || name=="longjmp" || name=="_resetstkoflw"))
        return true;
    if (library=="ucrtbase.dll" && name=="__intrinsic_setjmp") return true;
    if (crt && transmute::win64::crt::Signals::supports(name)) return true;
    if (library == "ucrtbase.dll") {
        if (transmute::win64::crt::checked_string_export(name)) return true;
        constexpr Name init[]{
            "_initialize_onexit_table","_register_onexit_function","_execute_onexit_table","_crt_atexit",
            "_configure_narrow_argv","_configure_wide_argv","__p___argc","__p___argv","__p___wargv",
            "_initialize_narrow_environment","_initialize_wide_environment",
            "_get_initial_narrow_environment","_get_initial_wide_environment","_set_app_type","__acrt_iob_func"
        };
        if (contains(init,name)) return true;
    }
    if (library == "msvcr120.dll" || library == "msvcrt.dll") {
        constexpr Name legacy[]{"_malloc_crt","_calloc_crt","_lock","_unlock","__iob_func"};
        if (contains(legacy,name)) return true;
    }
    if (library=="msvcr120.dll" && name=="__clean_type_info_names_internal") return true;
    if (library=="msvcrt.dll" && (name=="?terminate@@YAXXZ" || name=="_CxxThrowException" ||
                                  name=="__CxxFrameHandler")) return true;
    if ((library=="vcruntime140.dll" || library=="msvcr120.dll") &&
        (name=="__CxxFrameHandler3" || name=="_CxxThrowException")) return true;
    if (library == "vcruntime140_1.dll") return name == "__CxxFrameHandler4";
    if (library == "vcruntime140.dll") {
        constexpr Name runtime[]{"__intrinsic_setjmp","_setjmp","_setjmpex","longjmp","memcpy","memmove","memset","memcmp","__C_specific_handler","__C_specific_handler_noexcept","wcsstr",
                                 "memchr","strchr","strrchr","strstr","wcschr","wcsrchr",
                                 "__std_type_info_compare","__std_type_info_name","__std_type_info_destroy_list",
                                 "__std_exception_copy","__std_exception_destroy","__std_terminate","_purecall",
                                 "_set_purecall_handler","_get_purecall_handler","_SetWinRTOutOfMemoryExceptionCallback"};
        return contains(runtime,name);
    }
    if (library == "msvcp140.dll") {
        constexpr Name threads[]{"_Thrd_id","_Thrd_hardware_concurrency","_Thrd_yield",
                                 "_Query_perf_frequency","_Query_perf_counter"};
        return contains(threads,name) || StlSync::supports(name) || msvcp_export(name);
    }
    if (library == "msvcp140_2.dll") return name=="__std_smf_hypot3" || name=="__std_smf_hypot3f";
    if (crt && (transmute::win64::crt::math_export(name) || transmute::win64::crt::string_export(name) ||
                transmute::win64::crt::number_export(name) || transmute::win64::crt::ctype_export(name) ||
                transmute::win64::crt::Locale::supports(name) || transmute::win64::crt::Time::supports(name))) return true;
    const bool nt = library == "ntdll.dll";
    if (name=="NtClose" || name=="ZwClose") return nt;
    if (name=="ZwOpenFile" || name=="ZwCreateFile") return nt && FileApi::supports(name);
    if (name=="ZwCreateNamedPipeFile") return nt && ProcessApi::supports(name);
    constexpr Name strings[]{
        "memcpy","memmove","memset","memcmp","strlen","wcslen","strcmp","wcscmp","wcsstr"
    };
    constexpr Name startup[]{
        "__set_app_type","__setusermatherr","_initterm","_initterm_e","__getmainargs","__wgetmainargs",
        "__dllonexit","_onexit","atexit","_cexit","_c_exit","_isatty","_get_osfhandle","exit","_exit","_Exit","_endthreadex",
        "printf","puts","getenv","_wgetenv","_fileno"
    };
    if (contains(strings,name)) return crt || nt;
    if (name == "__C_specific_handler") return crt || nt || library == "kernel32.dll";
    if (contains(startup,name)) return crt;
    // The remaining classifications can use prefixes only after checking
    // the complete spelling against the implemented APIs.
    if (!supports(name)) return false;
    if (CertStores::supports(name)) return library == "crypt32.dll";
    if (name == "IsNetworkAlive") return library == "sensapi.dll";
    if (Interfaces::supports(name)) return library == "iphlpapi.dll";
    if (HttpSessions::supports(name)) return library == (name.starts_with("WinHttp") ? "winhttp.dll" : "wininet.dll");
    if (name == "AcceptEx" || name == "GetAcceptExSockaddrs" || name == "ConnectEx" || name == "DisconnectEx")
        return library == "mswsock.dll";
    if (name == "WSARecvMsg") return false; // reached only through SIO_GET_EXTENSION_FUNCTION_POINTER
    if (name.starts_with("WSA") || Loopback::supports(name) || HostSockets::supports(name) || Resolver::supports(name) ||
        name == "htons" || name == "htonl" ||
        name == "ntohs" || name == "ntohl") return library == "ws2_32.dll";
    if (Urls::supports(name)) return library == (name.starts_with("WinHttp") ? "winhttp.dll" : "wininet.dll");
    if (name.starts_with("RichEdit.")) return false; // COM methods, reached through vtables
    if (richedit::supports(name) || richedit::Services::supports(name))
        return library == "riched20.dll" || (library == "msftedit.dll" && name.find("TextServices") != name.npos);
    if (Gui::supports(name)) return library == gui_module(name);
    if (name == "MsgWaitForMultipleObjects" || name == "MsgWaitForMultipleObjectsEx") return library == "user32.dll";
    if (Clipboard::supports(name) || name.starts_with("LoadString") || name.starts_with("Char") ||
        name.starts_with("wsprintf") || name.starts_with("wvsprintf")) return library == "user32.dll";
    if (name.starts_with("lstrlen")) return kernel;
    if (Streams::supports(name) || name.starts_with('_') || name == "malloc" || name == "calloc" ||
        name == "realloc" || name == "free") return crt;
    if (name == "GetUserNameExW" || name == "GetUserNameExA" || SecurityPackages::supports(name))
        return library == "secur32.dll" || library == "sspicli.dll";
    if (name == "RtlGenRandom" || name == "SystemFunction036" ||
        name.starts_with("Event") || Registry::supports(name) || name == "OpenProcessToken" ||
        name == "LsaOpenPolicy" || name.starts_with("GetUserName") ||
        name == "GetTokenInformation" ||
        name == "AdjustTokenPrivileges" || name.find("Sid") != name.npos || name == "CheckTokenMembership" ||
        name.starts_with("DuplicateToken") || name == "OpenThreadToken" || name == "ImpersonateSelf" ||
        name == "RevertToSelf" || name == "MapGenericMask" ||
        name.find("SecurityDescriptor") != name.npos ||
        name.starts_with("GetFileSecurity") || name.starts_with("SetFileSecurity"))
        return library == "advapi32.dll";
    if (name.starts_with("Nt")) return nt;
    if (name.starts_with("Rtl")) {
        constexpr Name aliases[]{
            "RtlPcToFileHeader","RtlLookupFunctionEntry","RtlVirtualUnwind","RtlCaptureContext",
            "RtlUnwind","RtlUnwindEx","RtlRestoreContext","RtlAddFunctionTable","RtlDeleteFunctionTable",
            "RtlInstallFunctionTableCallback"
        };
        return nt || (kernel && contains(aliases,name));
    }
    if (name == "ImageNtHeader") return library == "dbghelp.dll";
    if (psapi_supports(name))
        return (name.starts_with("K32") || name.starts_with("QueryFullProcessImageName"))
            ? kernel : library=="psapi.dll";
    if (name.starts_with("GetUserProfileDirectory")) return library == "userenv.dll";
    if (name == "WinVerifyTrust") return library == "wintrust.dll";
    if (name == "IsNetworkAlive" || name == "IsDestinationReachableW") return library == "sensapi.dll";
    if (name == "timeGetTime") return library == "winmm.dll";
    if (VersionApi::supports(name)) return library == "version.dll";
    if (shell_strings::supports(name)) return library == "shlwapi.dll";
    // KernelBase also exports the shlwapi path functions.
    if (name.starts_with("Path")) return library == "shlwapi.dll" || library == "kernelbase.dll";
    if (name.starts_with("Color") || name.starts_with("Assoc"))
        return library == "shlwapi.dll";
    if (name.starts_with("SHGet") || name == "CommandLineToArgvW" || name.starts_with("DoEnvironmentSubst") ||
        name == "DllGetVersion")
        return library == "shell32.dll";
    if (Com::shell_supports(name)) return library == "shell32.dll";
    if (Com::shlwapi_supports(name)) return library == "shlwapi.dll";
    if (Com::supports(name) || name == "PropVariantClear" || name == "PropVariantCopy" ||
        name == "FreePropVariantArray")
        return library == "ole32.dll";
    if (Automation::supports(name))
        return library == "oleaut32.dll" || (library == "ole32.dll" && name.ends_with("ErrorInfo")); // both have these
    if (DirectWrite::supports(name)) return library == "dwrite.dll";
    if (Uniscribe::supports(name)) return library == "usp10.dll";
    if (Direct2D::supports(name)) return library == "d2d1.dll";
    if (GdiPlus::supports(name)) return library == "gdiplus.dll";
    if (Graphics::supports(name)) return library == Graphics::owner(name);
    return kernel;
}

} // namespace transmute::win64
