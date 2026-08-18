/*
 * Copyright 2004 Juan Lang
 * Copyright 2007 Kai Blin
 * Copyright 2017, 2018 Dmitry Timoshkov
 * Copyright 2026 Piotr Caban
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

#include <limits.h>
#include <stdarg.h>
#include <stdlib.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "wtypes.h"
#include "sspi.h"
#include "lsass_private.h"
#include "lsass.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(secur32);

struct package
{
    WCHAR module[MAX_PATH];
    HMODULE handle;
    ULONG table_no;
    SecPkgInfoW info;
};

static struct package *packages;
static ULONG packages_count;

static const char *debugstr_as( const LSA_STRING *str )
{
    if (!str) return "<null>";
    return debugstr_an( str->Buffer, str->Length );
}

static NTSTATUS NTAPI lsa_CreateLogonSession( LUID *logon_id )
{
    FIXME( "%p: stub\n", logon_id );
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS NTAPI lsa_DeleteLogonSession( LUID *logon_id )
{
    FIXME( "%p: stub\n", logon_id );
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS NTAPI lsa_AddCredential( LUID *logon_id, ULONG package_id,
        LSA_STRING *primary_key, LSA_STRING *credentials )
{
    FIXME( "%p,%lu,%s,%s: stub\n", logon_id, package_id,
            debugstr_as(primary_key), debugstr_as(credentials) );
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS NTAPI lsa_GetCredentials( LUID *logon_id, ULONG package_id,
        ULONG *context, BOOLEAN retrieve_all, LSA_STRING *primary_key,
        ULONG *primary_key_len, LSA_STRING *credentials )
{
    FIXME( "%p,%#lx,%p,%d,%p,%p,%p: stub\n", logon_id, package_id, context,
            retrieve_all, primary_key, primary_key_len, credentials );
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS NTAPI lsa_DeleteCredential( LUID *logon_id,
        ULONG package_id, LSA_STRING *primary_key )
{
    FIXME( "%p,%#lx,%s: stub\n", logon_id, package_id, debugstr_as(primary_key) );
    return STATUS_NOT_IMPLEMENTED;
}

static void * NTAPI lsa_AllocateLsaHeap( ULONG size )
{
    TRACE( "%lu\n", size );
    return malloc( size );
}

static void NTAPI lsa_FreeLsaHeap( void *p )
{
    TRACE( "%p\n", p );
    free( p );
}

static NTSTATUS NTAPI lsa_AllocateClientBuffer( PLSA_CLIENT_REQUEST req, ULONG size, void **p )
{
    TRACE( "%p,%lu,%p\n", req, size, p );
    *p = malloc( size );
    return *p ? STATUS_SUCCESS : STATUS_NO_MEMORY;
}

static NTSTATUS NTAPI lsa_FreeClientBuffer( PLSA_CLIENT_REQUEST req, void *p )
{
    TRACE( "%p,%p\n", req, p );
    free( p );
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI lsa_CopyToClientBuffer( PLSA_CLIENT_REQUEST req, ULONG size, void *client, void *buf )
{
    TRACE( "%p,%lu,%p,%p\n", req, size, client, buf );
    memcpy( client, buf, size );
    return STATUS_SUCCESS;
}

static NTSTATUS NTAPI lsa_CopyFromClientBuffer( PLSA_CLIENT_REQUEST req, ULONG size, void *buf, void *client )
{
    TRACE( "%p,%lu,%p,%p\n", req, size, buf, client );
    memcpy( buf, client, size );
    return STATUS_SUCCESS;
}

static LSA_DISPATCH_TABLE lsa_dispatch =
{
    lsa_CreateLogonSession,
    lsa_DeleteLogonSession,
    lsa_AddCredential,
    lsa_GetCredentials,
    lsa_DeleteCredential,
    lsa_AllocateLsaHeap,
    lsa_FreeLsaHeap,
    lsa_AllocateClientBuffer,
    lsa_FreeClientBuffer,
    lsa_CopyToClientBuffer,
    lsa_CopyFromClientBuffer
};

static BOOL init_package( const WCHAR *module, HMODULE handle, SpLsaModeInitializeFn init )
{
    SECPKG_FUNCTION_TABLE *tables;
    struct package *new_packages;
    ULONG api_version, count, i;
    SecPkgInfoW info;
    LSA_STRING *name;
    BOOL ret = FALSE;

    if (!init) return FALSE;
    if (init( SECPKG_INTERFACE_VERSION, &api_version, &tables, &count ))
        return FALSE;

    if (!tables || !count || count > UINT_MAX / sizeof(*packages) - packages_count) return FALSE;
    if (!(new_packages = realloc( packages, (packages_count + count) * sizeof(*packages) ))) return FALSE;
    packages = new_packages;

    for (i = 0; i < count; i++)
    {
        if (!tables[i].InitializePackage || !tables[i].Initialize || !tables[i].GetInfo) continue;
        if (tables[i].InitializePackage( packages_count, &lsa_dispatch, NULL, NULL, &name ))
            continue;

        TRACE( "name %s, version %#lx, api table %p\n", debugstr_as(name), api_version, &tables[i] );
        lsa_FreeLsaHeap( name );

        if (tables[i].Initialize( packages_count, NULL /* FIXME: params */, NULL ))
            continue;
        if (tables[i].GetInfo( &info ) || !info.Name) continue;

        wcscpy( packages[packages_count].module, module );
        packages[packages_count].handle = ret ? NULL : handle;
        packages[packages_count].table_no = i;
        packages[packages_count].info = info;
        packages_count++;
        ret = TRUE;
    }

    return ret;
}

BOOL load_auth_packages( void )
{
    DWORD err, i;
    HKEY root;

    /* "Negotiate" has package id 0, .Net depends on this. */
    if (!init_package( L"", NULL, nego_SpLsaModeInitialize )) return FALSE;

    err = RegOpenKeyExW( HKEY_LOCAL_MACHINE, L"System\\CurrentControlSet\\Control\\Lsa", 0, KEY_READ, &root );
    if (err != ERROR_SUCCESS) return TRUE;

    for (i = 0;; i++)
    {
        WCHAR name[MAX_PATH];
        SpLsaModeInitializeFn init;
        HMODULE hmod;

        err = RegEnumKeyW( root, i, name, MAX_PATH );
        if (err != ERROR_SUCCESS) break;

        if (wcspbrk( name, L"\\/:" )) continue;
        hmod = LoadLibraryExW( name, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32 );
        if (!hmod) continue;
        init = (void *)GetProcAddress( hmod, "SpLsaModeInitialize" );
        if (!init_package( name, hmod, init ))
            FreeLibrary( hmod );
    }

    RegCloseKey( root );
    return TRUE;
}

void free_auth_packages( void )
{
    while (packages_count)
    {
        HMODULE module = packages[--packages_count].handle;
        if (module) FreeLibrary( module );
    }
    free( packages );
    packages = NULL;
}

NTSTATUS __cdecl get_packages( handle_t binding, ULONG *count, package_info **out )
{
    ULONG i;

    *count = 0;
    *out = MIDL_user_allocate( sizeof(**out) * packages_count );
    if (!*out) return SEC_E_INSUFFICIENT_MEMORY;

    for (i = 0; i < packages_count; i++)
    {
        package_info *p = *out + i;

        /* RPC frees the strings after marshalling the reply. */
        p->table_no = packages[i].table_no;
        p->module_name = packages[i].module[0] ? wcsdup( packages[i].module ) : NULL;
        p->info = packages[i].info;
        p->info.Name = wcsdup( packages[i].info.Name );
        p->info.Comment = packages[i].info.Comment ? wcsdup( packages[i].info.Comment ) : NULL;
        if (!p->info.Name || (packages[i].module[0] && !p->module_name)
                || (packages[i].info.Comment && !p->info.Comment))
        {
            do
            {
                p = *out + i;
                free( p->module_name );
                free( p->info.Name );
                free( p->info.Comment );
            } while (i--);
            MIDL_user_free( *out );
            *out = NULL;
            return SEC_E_INSUFFICIENT_MEMORY;
        }
    }
    *count = packages_count;
    return SEC_E_OK;
}
