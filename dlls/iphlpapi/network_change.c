/*
 * Network topology change monitoring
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

#include "winsock2.h"
#include "ws2ipdef.h"
#include "iphlpapi.h"
#include "netiodef.h"
#include "wine/nsi.h"
#include "wine/debug.h"
#include "network_change.h"

WINE_DEFAULT_DEBUG_CHANNEL(nsi);

static BOOL initialized, monitoring;

static struct connectivity_notification
{
    const NPI_MODULEID *module;
    DWORD table;
    HANDLE device;
    OVERLAPPED overlapped;
    BOOL pending;
} notifications[] =
{
    {&NPI_MS_IPV4_MODULEID, NSI_IP_UNICAST_TABLE},
    {&NPI_MS_IPV6_MODULEID, NSI_IP_UNICAST_TABLE},
    {&NPI_MS_IPV4_MODULEID, NSI_IP_FORWARD_TABLE},
    {&NPI_MS_IPV6_MODULEID, NSI_IP_FORWARD_TABLE},
    {&NPI_MS_NDIS_MODULEID, NSI_NDIS_IFINFO_TABLE},
};

void free_network_change_monitor(void)
{
    unsigned int i;
    DWORD bytes;

    for (i = 0; i < ARRAY_SIZE(notifications); ++i)
    {
        struct connectivity_notification *notification = &notifications[i];

        if (notification->pending)
        {
            NsiCancelChangeNotification(&notification->overlapped);
            /* Cancellation can return before the IOSB and event are updated. */
            WaitForSingleObject(notification->overlapped.hEvent, INFINITE);
            GetOverlappedResult(notification->device, &notification->overlapped, &bytes, FALSE);
            notification->pending = FALSE;
        }
        if (notification->overlapped.hEvent) CloseHandle(notification->overlapped.hEvent);
        notification->overlapped.hEvent = NULL;
        /* The notification device handle belongs to NSI and is shared. */
    }
    monitoring = FALSE;
}

static BOOL arm_notification(struct connectivity_notification *notification)
{
    DWORD err;

    ResetEvent(notification->overlapped.hEvent);
    err = NsiRequestChangeNotification(0, notification->module, notification->table,
                                     &notification->overlapped, &notification->device);
    notification->pending = !err || err == ERROR_IO_PENDING;
    return notification->pending;
}

static void start_notifications(void)
{
    unsigned int i;

    initialized = TRUE;
    for (i = 0; i < ARRAY_SIZE(notifications); ++i)
    {
        struct connectivity_notification *notification = &notifications[i];

        if (!(notification->overlapped.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL)) ||
            !arm_notification(notification))
        {
            WARN("Network change monitoring unavailable, querying connectivity directly.\n");
            free_network_change_monitor();
            return;
        }
    }
    monitoring = TRUE;
}

BOOL watch_network_changes(BOOL *changed)
{
    unsigned int i;
    DWORD bytes, err;

    *changed = FALSE;
    if (!initialized) start_notifications();
    if (!monitoring) return FALSE;

    for (i = 0; i < ARRAY_SIZE(notifications); ++i)
    {
        struct connectivity_notification *notification = &notifications[i];

        /* No server calls on the unchanged fast path. */
        if (!HasOverlappedIoCompleted(&notification->overlapped)) continue;
        /* IOSB publication precedes the event signal. Drain that signal before
         * resetting the event and reusing the OVERLAPPED for another request. */
        WaitForSingleObject(notification->overlapped.hEvent, INFINITE);
        *changed = TRUE;
        notification->pending = FALSE;
        err = GetOverlappedResult(notification->device, &notification->overlapped, &bytes, FALSE) ?
              ERROR_SUCCESS : GetLastError();
        /* The thread which issued the request may have exited. Rearming also
         * covers any network changes while that request was cancelled. */
        if ((err && err != ERROR_OPERATION_ABORTED) || !arm_notification(notification))
        {
            WARN("Network change monitoring failed, querying connectivity directly.\n");
            free_network_change_monitor();
            return FALSE;
        }
    }
    return TRUE;
}
