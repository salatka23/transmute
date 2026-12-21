// A system without printers: the display is the only device CreateDC
// knows, the spooler server enumerates nothing and print dialogs report
// that there is no default printer. Logical palettes work as objects on
// the true-colour display, where realizing them changes nothing.
#include "api.h"

typedef struct { u16 version, count; u32 entries[4]; } log_palette;
typedef struct { int size; const u16 *name, *output, *type; u32 flags; } doc_info;

IMPORT handle CreateDCW(const u16*, const u16*, const u16*, const void*);
IMPORT handle CreateICW(const u16*, const u16*, const u16*, const void*);
IMPORT int DeleteDC(handle);
IMPORT int GetDeviceCaps(handle, int);
IMPORT u32 GetObjectType(handle);
IMPORT handle GetStockObject(int);
IMPORT int DeleteObject(handle);
IMPORT int GetObjectW(handle, int, void*);
IMPORT handle GetCurrentObject(handle, u32);
IMPORT handle GetDC(handle);
IMPORT int ReleaseDC(handle, handle);
IMPORT handle CreatePalette(const log_palette*);
IMPORT handle CreateHalftonePalette(handle);
IMPORT u32 GetPaletteEntries(handle, u32, u32, u32*);
IMPORT u32 SetPaletteEntries(handle, u32, u32, const u32*);
IMPORT int AnimatePalette(handle, u32, u32, const u32*);
IMPORT int ResizePalette(handle, u32);
IMPORT u32 GetNearestPaletteIndex(handle, u32);
IMPORT handle SelectPalette(handle, handle, int);
IMPORT u32 RealizePalette(handle);
IMPORT u32 GetSystemPaletteEntries(handle, u32, u32, u32*);
IMPORT u32 GetSystemPaletteUse(handle);
IMPORT u32 SetSystemPaletteUse(handle, u32);
IMPORT int UpdateColors(handle);
IMPORT int StartDocW(handle, const doc_info*);
IMPORT int EndDoc(handle);
IMPORT int StartPage(handle);
IMPORT int EndPage(handle);
IMPORT int AbortDoc(handle);
IMPORT int Escape(handle, int, int, const void*, void*);
IMPORT int OpenPrinterW(const u16*, handle*, void*);
IMPORT int ClosePrinter(handle);
IMPORT int EnumPrintersW(u32, const u16*, u32, void*, u32, u32*, u32*);
IMPORT int GetDefaultPrinterW(u16*, u32*);
IMPORT int DocumentPropertiesW(handle, handle, const u16*, void*, void*, u32);
IMPORT int GetPrinterW(handle, u32, void*, u32, u32*);
IMPORT int PrintDlgW(void*);
IMPORT u32 PrintDlgExW(void*);
IMPORT int PageSetupDlgW(void*);
IMPORT u32 CommDlgExtendedError(void);
IMPORT int GetICMProfileW(handle, u32*, u16*);

static const u16 display_name[] = {'D', 'I', 'S', 'P', 'L', 'A', 'Y', 0};
static const u16 adapter_name[] = {'\\', '\\', '.', '\\', 'D', 'I', 'S', 'P', 'L', 'A', 'Y', '1', 0};
static const u16 printer_name[] = {'L', 'a', 's', 'e', 'r', 0};

int entry(void) {
    // The display as a device context; printer devices are unknown.
    handle screen = CreateDCW(display_name, 0, 0, 0);
    if (!screen || GetObjectType(screen) != 3 || GetDeviceCaps(screen, 12) < 24) return 1; // BITSPIXEL
    handle info = CreateICW(display_name, 0, 0, 0);
    if (!info || !DeleteDC(info)) return 2;
    // Monitor enumerators pass MONITORINFOEX.szDevice as the driver.
    handle adapter = CreateDCW(adapter_name, 0, 0, 0);
    if (!adapter || GetDeviceCaps(adapter, 12) < 24 || !DeleteDC(adapter)) return 2;
    // No color profile is installed for the display.
    u32 profile_size = 0;
    SetLastError(0);
    if (GetICMProfileW(screen, &profile_size, 0) || GetLastError() != 2) return 2;
    SetLastError(0);
    if (CreateDCW(0, printer_name, 0, 0) || GetLastError() != 1801) return 3;

    // The display has no palette: RASTERCAPS lacks RC_PALETTE and the
    // system palette is static, holding the 20 reserved colours.
    if (GetDeviceCaps(screen, 38) & 0x100 || GetSystemPaletteUse(screen) != 1) return 4;
    u32 system[256];
    if (GetSystemPaletteEntries(screen, 0, 256, system) != 256 || system[0] != 0 || system[255] != 0xffffff ||
        system[7] != 0xc0c0c0) return 5;
    if (SetSystemPaletteUse(screen, 2) != 0 || !UpdateColors(screen)) return 6;

    // Logical palettes.
    handle stock = GetStockObject(15);
    if (GetObjectType(stock) != 5 || GetCurrentObject(screen, 5) != stock) return 7;
    u16 count = 0;
    if (GetObjectW(stock, sizeof(count), &count) != 2 || count != 20) return 8;
    log_palette lp = {0x300, 4, {0x0000ff, 0x00ff00, 0xff0000, 0x808080}};
    handle palette = CreatePalette(&lp);
    if (!palette || GetObjectType(palette) != 5) return 9;
    lp.version = 0x200;
    if (CreatePalette(&lp)) return 10;
    u32 entries[4] = {0};
    if (GetPaletteEntries(palette, 0, 0, 0) != 4 || GetPaletteEntries(palette, 1, 8, entries) != 3 ||
        entries[0] != 0x00ff00 || entries[2] != 0x808080) return 11;
    if (GetNearestPaletteIndex(palette, 0x0000f0) != 0 || GetNearestPaletteIndex(palette, 0x707070) != 3) return 12;
    const u32 yellow = 0x00ffff, reserved = 0x01ffffff;
    if (SetPaletteEntries(palette, 3, 1, &yellow) != 1 || GetNearestPaletteIndex(palette, 0x00f0f0) != 3) return 13;
    // AnimatePalette changes only PC_RESERVED entries.
    if (!AnimatePalette(palette, 0, 1, &yellow) || GetPaletteEntries(palette, 0, 1, entries) != 1 ||
        entries[0] != 0x0000ff) return 14;
    if (SetPaletteEntries(palette, 0, 1, &reserved) != 1 || !AnimatePalette(palette, 0, 1, &yellow) ||
        GetPaletteEntries(palette, 0, 1, entries) != 1 || entries[0] != yellow) return 15;
    if (!ResizePalette(palette, 6) || GetPaletteEntries(palette, 0, 0, 0) != 6 || GetObjectW(palette, 2, &count) != 2 ||
        count != 6) return 16;
    if (SelectPalette(screen, palette, 0) != stock || GetCurrentObject(screen, 5) != palette) return 17;
    if (RealizePalette(screen) != 0) return 18;
    if (DeleteObject(palette)) return 19; // still selected
    if (SelectPalette(screen, stock, 0) != palette || !DeleteObject(palette) || GetObjectType(palette)) return 20;
    handle halftone = CreateHalftonePalette(screen);
    if (!halftone || GetPaletteEntries(halftone, 0, 0, 0) != 256 || !DeleteObject(halftone)) return 21;

    // Documents need a printer DC; escapes report themselves unsupported.
    doc_info doc = {sizeof(doc), printer_name, 0, 0, 0};
    if (StartDocW(screen, &doc) > 0 || StartPage(screen) > 0 || EndPage(screen) > 0 || EndDoc(screen) > 0 ||
        AbortDoc(screen) > 0) return 22;
    int query = 0x1001; // a private escape number
    if (Escape(screen, 8, sizeof(query), &query, 0) != 0) return 23; // QUERYESCSUPPORT
    if (!DeleteDC(screen) || DeleteDC(screen)) return 24;

    // The spooler: the local server opens and enumerates nothing.
    handle server = 0, printer = 0;
    if (!OpenPrinterW(0, &server, 0) || !server) return 25;
    u32 needed = 1, returned = 1;
    if (!EnumPrintersW(6, 0, 2, 0, 0, &needed, &returned) || needed || returned) return 26; // LOCAL|CONNECTIONS
    SetLastError(0);
    if (OpenPrinterW(printer_name, &printer, 0) || GetLastError() != 1801) return 27;
    u16 name[64];
    u32 length = 64;
    SetLastError(0);
    if (GetDefaultPrinterW(name, &length) || GetLastError() != 2) return 28;
    if (DocumentPropertiesW(0, 0, printer_name, 0, 0, 0) >= 0) return 29;
    if (GetPrinterW(server, 2, 0, 0, &needed)) return 30;
    if (!ClosePrinter(server) || ClosePrinter(server)) return 31;

    // Print dialogs: there is no default printer to show.
    u8 print[120] = {0}, setup[128] = {0}, extended[136] = {0};
    *(u32*)print = sizeof(print);
    if (PrintDlgW(print) || CommDlgExtendedError() != 0x1008) return 32; // PDERR_NODEFAULTPRN
    *(u32*)setup = sizeof(setup);
    if (PageSetupDlgW(setup) || CommDlgExtendedError() != 0x1008) return 33;
    *(u32*)print = 12;
    if (PrintDlgW(print) || CommDlgExtendedError() != 1) return 34; // CDERR_STRUCTSIZE
    *(u32*)extended = sizeof(extended);
    if (PrintDlgExW(extended) != 0x80070006u) return 35; // E_HANDLE: no owner
    return PRINT("GUI printing and palettes OK\n") ? 0 : 36;
}
