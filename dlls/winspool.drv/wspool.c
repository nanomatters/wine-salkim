/******************************************************************************
 * Print Spooler Functions
 *
 *
 * Copyright 1999 Thuy Nguyen
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */
#include <stdarg.h>

#include "windef.h"
#include "winbase.h"
#include "wingdi.h"
#include "winspool.h"
#include "winreg.h"
#include "winternl.h"
#include "ddk/winsplp.h"
#include "wine/debug.h"
#include "wine/unixlib.h"

#include "wspool.h"

WINE_DEFAULT_DEBUG_CHANNEL(winspool);

/* ############################### */

static CRITICAL_SECTION backend_cs;
static CRITICAL_SECTION_DEBUG backend_cs_debug =
{
    0, 0, &backend_cs,
    { &backend_cs_debug.ProcessLocksList, &backend_cs_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": backend_cs") }
};
static CRITICAL_SECTION backend_cs = { &backend_cs_debug, -1, 0, 0, 0, 0 };

/* ############################### */

HINSTANCE WINSPOOL_hInstance = NULL;

static HMODULE hlocalspl;
static CRITICAL_SECTION discovery_cs = { NULL, -1, 0, 0, 0, 0 };
static HANDLE init_mutex;
PRINTPROVIDOR *backend = NULL;

/* Printer discovery may load a provider or a driver. A caller in DllMain
 * must not wait for a thread that needs the loader lock. */
BOOL lock_printer_section( CRITICAL_SECTION *cs )
{
    if (TryEnterCriticalSection( cs )) return TRUE;
    if (RtlIsCriticalSectionLockedByThread( NtCurrentTeb()->Peb->LoaderLock )) return FALSE;
    EnterCriticalSection( cs );
    return TRUE;
}

/******************************************************************************
 * load_backend [internal]
 *
 * load and init our backend (the local printprovider: "localspl.dll")
 *
 * PARAMS
 *
 * RETURNS
 *  Success: TRUE
 *  Failure: FALSE and RPC_S_SERVER_UNAVAILABLE
 *
 * NOTES
 *  In windows, winspool.drv use RPC to interact with the spooler service
 *  (spoolsv.exe with spoolss.dll) and the spooler router (spoolss.dll) interact
 *  with the correct printprovider (localspl.dll for the local system)
 *
 */
BOOL load_backend(void)
{
    BOOL (WINAPI *pInitializePrintProvidor)(LPPRINTPROVIDOR, DWORD, LPWSTR);
    static PRINTPROVIDOR mybackend;
    HMODULE module;

    if (!lock_printer_section( &backend_cs ))
    {
        SetLastError( RPC_S_SERVER_UNAVAILABLE );
        return FALSE;
    }
    if (backend)
    {
        LeaveCriticalSection(&backend_cs);
        return TRUE;
    }
    if ((module = LoadLibraryA( "localspl.dll" )))
    {
        pInitializePrintProvidor = (void *)GetProcAddress( module, "InitializePrintProvidor" );
        if (pInitializePrintProvidor)
        {
            /* native localspl does not clear unused entries */
            memset(&mybackend, 0, sizeof(mybackend));
            if (pInitializePrintProvidor( &mybackend, sizeof(mybackend), NULL ))
            {
                hlocalspl = module;
                backend = &mybackend;
                LeaveCriticalSection(&backend_cs);
                TRACE("backend: %p (%p)\n", backend, hlocalspl);
                return TRUE;
            }
        }
        FreeLibrary( module );
    }

    LeaveCriticalSection(&backend_cs);

    WARN("failed to load the backend: %lu\n", GetLastError());
    SetLastError(RPC_S_SERVER_UNAVAILABLE);
    return FALSE;
}

/* Discovery calls back into winspool to register and open printers. Publish the
 * mutex under the recursive discovery lock before making any of those calls. */
HANDLE ensure_system_printers(void)
{
    DWORD error = GetLastError(), wait;
    BOOL created;
    HANDLE mutex;

    if (!lock_printer_section( &discovery_cs )) return NULL;
    if (init_mutex) goto done;
    if (!(init_mutex = CreateMutexW( NULL, TRUE, L"__WINE_WINSPOOL_MUTEX__" )))
    {
        ERR( "Failed to create mutex\n" );
        goto done;
    }

    created = GetLastError() != ERROR_ALREADY_EXISTS;
    wait = created ? WAIT_OBJECT_0 : WaitForSingleObject( init_mutex, INFINITE );
    if (wait == WAIT_FAILED)
    {
        CloseHandle( init_mutex );
        init_mutex = NULL;
        goto done;
    }
    if (created || wait == WAIT_ABANDONED) WINSPOOL_LoadSystemPrinters();
    ReleaseMutex( init_mutex );
done:
    mutex = init_mutex;
    LeaveCriticalSection( &discovery_cs );
    SetLastError( error );
    return mutex;
}

/******************************************************************************
 *  DllMain
 *
 * Winspool entry point.
 *
 */
BOOL WINAPI DllMain( HINSTANCE instance, DWORD reason, void *reserved )
{
    switch (reason)
    {
    case DLL_PROCESS_ATTACH:
        WINSPOOL_hInstance = instance;
        DisableThreadLibraryCalls( instance );
        if (!__wine_init_unix_call())
            UNIX_CALL( process_attach, NULL );
        break;

    case DLL_PROCESS_DETACH:
        if (reserved) break;
        if (init_mutex) CloseHandle( init_mutex );
        DeleteCriticalSection( &discovery_cs );
        DeleteCriticalSection(&backend_cs);
        if (hlocalspl) FreeLibrary( hlocalspl );
        break;
    }

    return TRUE;
}
