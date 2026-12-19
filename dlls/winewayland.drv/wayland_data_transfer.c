/*
 * Bounded transfers for Wayland data offers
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

#if 0
#pragma makedep unix
#endif

#include "config.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "waylanddrv.h"

#define MAX_OFFER_SIZE (16 * 1024 * 1024)

static BOOL wait_fd(int fd, short events, UINT64 deadline)
{
    struct pollfd pfd = {fd, events};
    int ret, timeout;

    do
    {
        UINT64 now = wayland_time_ms();
        if (now >= deadline) return FALSE;
        timeout = deadline - now;
        ret = poll(&pfd, 1, timeout);
    } while (ret == -1 && errno == EINTR);
    return ret > 0;
}

/* Called from a GUI thread, never the reader or with the offer lock held.
 * A stalled or partial transfer cannot be used as a selection or a drop. */
void *wayland_receive_data(int fd, size_t *size)
{
    UINT64 deadline = wayland_time_ms() + 1000;
    size_t capacity = 4096, used = 0;
    char *bytes = malloc(capacity);
    ssize_t n;

    if (!bytes) return NULL;
    while (wait_fd(fd, POLLIN, deadline))
    {
        if (used == capacity)
        {
            char *tmp;
            capacity = min(capacity * 2, MAX_OFFER_SIZE + 1);
            if (!(tmp = realloc(bytes, capacity))) break;
            bytes = tmp;
        }
        n = read(fd, bytes + used, capacity - used);
        if (!n && used)
        {
            *size = used;
            return bytes;
        }
        if (!n || (n < 0 && errno != EINTR && errno != EAGAIN)) break;
        if (n > 0) used += n;
        if (used > MAX_OFFER_SIZE) break;
    }
    free(bytes);
    return NULL;
}

struct pending_write
{
    int fd;
    size_t size;
    char bytes[];
};

static void *send_remaining(void *arg)
{
    struct pending_write *pending = arg;
    UINT64 deadline = wayland_time_ms() + 5000;
    size_t offset = 0;

    while (offset < pending->size && wait_fd(pending->fd, POLLOUT, deadline))
    {
        ssize_t n = write(pending->fd, pending->bytes + offset, pending->size - offset);
        if (!n || (n < 0 && errno != EINTR && errno != EAGAIN)) break;
        if (n > 0) offset += n;
    }
    close(pending->fd);
    free(pending);
    return NULL;
}

/* Never block Wayland dispatch on a slow consumer. A small offer usually
 * fits in the pipe, so only a partial write needs a private copy and worker. */
void wayland_send_data(int fd, const void *bytes, size_t size)
{
    struct pending_write *pending;
    pthread_t thread;
    ssize_t n;
    int flags;

    if (!size || size > MAX_OFFER_SIZE || (flags = fcntl(fd, F_GETFL)) < 0 ||
        fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) goto done;
    n = write(fd, bytes, size);
    if (n < 0 && errno != EAGAIN && errno != EINTR) goto done;
    if (n < 0) n = 0;
    if ((size_t)n == size) goto done;
    if (!(pending = malloc(sizeof(*pending) + size - n))) goto done;
    memcpy(pending->bytes, (const char *)bytes + n, size - n);
    pending->size = size - n;
    pending->fd = fd;
    if (!pthread_create(&thread, NULL, send_remaining, pending))
    {
        pthread_detach(thread);
        return;
    }
    free(pending);
done:
    close(fd);
}
