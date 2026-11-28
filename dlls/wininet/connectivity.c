/*
 * Network connectivity state
 *
 * Copyright 2026 Erhan Bilgili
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

#include <stdlib.h>
#include "winsock2.h"
#include "ws2ipdef.h"
#include "windef.h"
#include "winbase.h"
#include "iphlpapi.h"
#include "wininet.h"
#include "network_change.h"

static SRWLOCK connectivity_lock = SRWLOCK_INIT;
static BOOL valid;
static DWORD connected_state;

static DWORD query_connected_state(DWORD *status)
{
    IP_ADAPTER_ADDRESSES *buf, *aa;
    ULONG size = 15000;
    DWORD err;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER |
                        GAA_FLAG_SKIP_FRIENDLY_NAME | GAA_FLAG_INCLUDE_GATEWAYS;

    /* Avoid enumerating all adapters just to determine the buffer size. */
    if (!(buf = malloc(size))) return ERROR_NOT_ENOUGH_MEMORY;
    while ((err = GetAdaptersAddresses(AF_UNSPEC, flags, NULL, buf, &size)))
    {
        free(buf);
        if (err != ERROR_BUFFER_OVERFLOW)
        {
            if (err != ERROR_NO_DATA) return err;
            buf = NULL;
            break;
        }
        if (!(buf = malloc(size))) return ERROR_NOT_ENOUGH_MEMORY;
    }

    *status = INTERNET_RAS_INSTALLED;
    for (aa = buf; aa; aa = aa->Next)
    {
        if (aa->FirstUnicastAddress) *status |= INTERNET_CONNECTION_OFFLINE;
        if (aa->FirstGatewayAddress)
        {
            *status &= ~INTERNET_CONNECTION_OFFLINE;
            *status |= INTERNET_CONNECTION_LAN;
            break;
        }
    }
    free(buf);
    return ERROR_SUCCESS;
}

DWORD get_connected_state(DWORD *status)
{
    DWORD err = ERROR_SUCCESS;
    BOOL changed;

    AcquireSRWLockExclusive(&connectivity_lock);
    if (!watch_network_changes(&changed))
    {
        ReleaseSRWLockExclusive(&connectivity_lock);
        return query_connected_state(status);
    }
    if (changed || !valid)
    {
        /* All watches are armed before the snapshot. Changes during the query
         * leave a completed watch and invalidate this snapshot on the next call. */
        err = query_connected_state(&connected_state);
        valid = !err;
    }
    if (!err) *status = connected_state;
    ReleaseSRWLockExclusive(&connectivity_lock);
    return err;
}

void free_connected_state(void)
{
    /* No callback or worker executing Wininet code can race DLL unloading. */
    free_network_change_monitor();
}
