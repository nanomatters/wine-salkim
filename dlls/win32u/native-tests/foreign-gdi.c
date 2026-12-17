/* SPDX-License-Identifier: LGPL-2.1-or-later
 *
 * Build with x86_64-w64-mingw32-gcc foreign-gdi.c -lgdi32 -lpsapi -o foreign-gdi.exe
 * Run in a fresh Wine prefix on a private Wayland display with one output.
 */

#include <windows.h>
#include <psapi.h>
#include <stdio.h>

/* The foreign desktop bitmap is a private 32-bpp DIB section. */
static void *find_bitmap( SIZE_T size )
{
    MEMORY_BASIC_INFORMATION info;
    SYSTEM_INFO system;
    BYTE *addr = NULL, *found = NULL;

    GetSystemInfo( &system );
    size = (size + system.dwPageSize - 1) & ~((SIZE_T)system.dwPageSize - 1);
    while (VirtualQuery( addr, &info, sizeof(info) ))
    {
        if (info.State == MEM_COMMIT && info.Type == MEM_PRIVATE && info.Protect == PAGE_READWRITE &&
            info.BaseAddress == info.AllocationBase && info.RegionSize == size)
        {
            if (found) return NULL;
            found = info.BaseAddress;
        }
        addr = (BYTE *)info.BaseAddress + info.RegionSize;
        if (!addr) break;
    }
    return found;
}

int main(void)
{
    PSAPI_WORKING_SET_EX_INFORMATION page = {0};
    SIZE_T size;
    HDC dc;
    MSG msg;

    SetProcessDPIAware();
    if (!(dc = GetDC( NULL ))) return 1;
    size = (SIZE_T)GetDeviceCaps( dc, HORZRES ) * GetDeviceCaps( dc, VERTRES ) * 4;
    ReleaseDC( NULL, dc );
    PeekMessageW( &msg, NULL, 0, 0, PM_NOREMOVE );

    if (!(page.VirtualAddress = find_bitmap( size )))
    {
        fprintf( stderr, "Could not identify a unique desktop bitmap of %zu bytes.\n", (size_t)size );
        return 77;
    }
    if (!QueryWorkingSetEx( GetCurrentProcess(), &page, sizeof(page) )) return 1;
    if (page.VirtualAttributes.Valid)
    {
        fprintf( stderr, "Querying display properties populated the bitmap.\n" );
        return 1;
    }

    if (!(dc = GetDC( NULL ))) return 1;
    if (GetPixel( dc, 0, 0 ) != RGB(255,255,255) ) return 1;
    ReleaseDC( NULL, dc );
    if (!QueryWorkingSetEx( GetCurrentProcess(), &page, sizeof(page) )) return 1;
    if (!page.VirtualAttributes.Valid) return 1;
    return 0;
}
