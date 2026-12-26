/*
 * uMTP Responder
 * Copyright (c) 2018 - 2025 Viveris Technologies
 *
 * uMTP Responder is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public
 * License as published by the Free Software Foundation; either
 * version 3.0 of the License, or (at your option) any later version.
 *
 * uMTP Responder is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License version 3 for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with uMTP Responder; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 */

/**
 * @file   inotify.c
 * @brief  inotify file system events handler.
 * @author Jean-François DEL NERO <Jean-Francois.DELNERO@viveris.fr>
 */

#include "buildconf.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <poll.h>
#include <errno.h>

#include "mtp.h"
#include "mtp_helpers.h"
#include "mtp_constant.h"
#include "mtp_datasets.h"

#include "usb_gadget_fct.h"
#include "fs_handles_db.h"
#include "inotify.h"
#include "logs_out.h"

/* 上游是 32KB，但 inotify_buffer 是 inotify_thread 的栈上数组，而该线程栈只有
 * 32KB（AIO_STACK_DEFAULT）——单帧 33KB 直接踩穿，主机一粘贴文件（IN_CREATE）
 * 就 SIGSEGV。4KB 足够：内核只要求 >= 单事件大小(~272B)，事件多了分次 read。 */
#define INOTIFY_RD_BUF_SIZE ( 4*1024 )

/* Directory handles are only valid under inotify_mutex. A watch can
 * represent multiple exported roots, so collect all replies before doing
 * any potentially blocking endpoint I/O. */
static uint32_t update_entry(mtp_ctx *ctx, const struct inotify_event *event,
                             fs_entry *parent, uint32_t code)
{
	filefoundinfo info = {0};
	if (code == MTP_EVENT_OBJECT_ADDED) {
		char *root = mtp_get_storage_root(ctx, parent->storage_id);
		char *path = root ? build_full_path(ctx->fs_db, root, parent) : NULL;
		if (!path) return 0;
		char *file = NULL;
		int len = asprintf(&file, "%s/%s", path, event->name);
		free(path);
		if (len < 0) return 0;
		/* A create immediately followed by unlink can already be gone. */
		int exists = fs_entry_stat(file, &info);
		free(file);
		if (!exists) return 0;
	} else {
		size_t len = strnlen(event->name, event->len);
		if (len > FS_HANDLE_MAX_FILENAME_SIZE) return 0;
		memcpy(info.filename, event->name, len);
		info.filename[len] = '\0';
	}

	fs_entry *entry = search_entry(ctx->fs_db, &info, parent->handle, parent->storage_id);
	if (code == MTP_EVENT_OBJECT_ADDED) {
		if (entry) return 0;
		entry = add_entry(ctx->fs_db, &info, parent->handle, parent->storage_id);
	} else if (entry && code == MTP_EVENT_OBJECT_REMOVED) {
		entry->flags |= ENTRY_IS_DELETED;
		if (entry->watch_descriptor != -1) {
			inotify_handler_rmwatch(ctx, entry->watch_descriptor);
			entry->watch_descriptor = -1;
		}
	}
	return entry ? entry->handle : 0;
}

static void *inotify_thread(void *arg)
{
	mtp_ctx *ctx = arg;
	struct pollfd notify = { .fd = ctx->inotify_fd, .events = POLLIN };
	char buffer[INOTIFY_RD_BUF_SIZE] __attribute__((aligned(__alignof__(struct inotify_event))));
	uint32_t *handles = NULL;
	size_t capacity = 0;
	prctl(PR_SET_NAME, (unsigned long)__func__);

	while (!ctx->inotify_stopping) {
		int ready = poll(&notify, 1, 250);
		if (!ready || (ready < 0 && errno == EINTR)) continue;
		if (ready < 0 || !(notify.revents & POLLIN) || ctx->inotify_stopping) break;
		ssize_t length = read(notify.fd, buffer, sizeof(buffer));
		if (length < 0 && (errno == EINTR || errno == EAGAIN)) continue;
		if (length <= 0) break;

		size_t i = 0;
		while (i + sizeof(struct inotify_event) <= (size_t)length && !ctx->inotify_stopping) {
			const struct inotify_event *event = (const void *)(buffer + i);
			i += sizeof(*event);
			if (event->len > (size_t)length - i) break;
			i += event->len;
			if (!event->len) continue;

			uint32_t code;
			if (event->mask & (IN_CREATE | IN_MOVED_TO)) code = MTP_EVENT_OBJECT_ADDED;
			else if (event->mask & (IN_DELETE | IN_MOVED_FROM)) code = MTP_EVENT_OBJECT_REMOVED;
			else if (event->mask & IN_MODIFY) code = MTP_EVENT_OBJECT_INFO_CHANGED;
			else continue;

			size_t count = 0;
			if (pthread_mutex_lock(&ctx->inotify_mutex)) goto done;
			for (fs_entry *entry = ctx->fs_db->entry_list; entry; entry = entry->next) {
				if ((entry->flags & ENTRY_IS_DELETED) || entry->watch_descriptor != event->wd) continue;
				uint32_t handle = update_entry(ctx, event, entry, code);
				if (!handle) continue;
				if (count == capacity) {
					size_t n = capacity ? capacity * 2 : 4;
					uint32_t *p = realloc(handles, n * sizeof(*p));
					if (!p) {
						PRINT_ERROR("Cannot buffer MTP file notification");
						continue;
					}
					handles = p;
					capacity = n;
				}
				handles[count++] = handle;
			}
			pthread_mutex_unlock(&ctx->inotify_mutex);
			for (size_t n = 0; n < count && !ctx->inotify_stopping; ++n)
				mtp_push_event(ctx, code, 1, &handles[n]);
		}
	}
done:
	free(handles);
	return NULL;
}

int inotify_handler_init( mtp_ctx * ctx )
{
	if( ctx )
	{
		atomic_init(&ctx->inotify_stopping, 0);
        ctx->inotify_fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
        if (ctx->inotify_fd < 0) return 0;

		PRINT_DEBUG("init_inotify_handler : inotify_fd = %d", ctx->inotify_fd);

		{
			/* 小栈：musl 默认 128KB/线程，见内存预算 */
			extern int mtp_module_create_inotify_thread(pthread_t * t, void *(*fn)(void *), void * arg);
			if (mtp_module_create_inotify_thread(&ctx->inotify_thread, inotify_thread, ctx)) {
                close(ctx->inotify_fd);
                ctx->inotify_fd = -1;
                return 0;
            }
		}

		return 1;
	}

	return 0;
}

int inotify_handler_deinit( mtp_ctx * ctx )
{
	if( ctx )
	{
		if( ctx->inotify_fd != -1 )
		{
			ctx->inotify_stopping = 1;
			mtp_join_worker(ctx->inotify_thread);
			close( ctx->inotify_fd );
			ctx->inotify_fd = -1;
			/* No more writers can queue events from the closing session. */
			flush_usb_events(ctx->usb_ctx);
		}

		return 1;
	}

	return 0;
}

int inotify_handler_addwatch( mtp_ctx * ctx, char * path )
{
	if( ctx->inotify_fd != -1 )
	{
		if( !ctx->no_inotify )
		{
			return inotify_add_watch( ctx->inotify_fd, path, IN_CREATE | IN_DELETE | IN_MODIFY | IN_MOVED_FROM | IN_MOVED_TO );
		}
	}

	return -1;
}

int inotify_handler_rmwatch( mtp_ctx * ctx, int wd )
{
	if( ctx->inotify_fd != -1 && wd != -1 )
	{
		return inotify_rm_watch( ctx->inotify_fd, wd );
	}

	return -1;
}
