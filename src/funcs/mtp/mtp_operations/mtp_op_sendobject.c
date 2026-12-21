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
 * @file   mtp_op_sendobject.c
 * @brief  send object operation.
 * @author Jean-François DEL NERO <Jean-Francois.DELNERO@viveris.fr>
 */

#include "buildconf.h"

#include <inttypes.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/stat.h>

#include "logs_out.h"

#include "mtp.h"
#include "mtp_helpers.h"
#include "mtp_constant.h"
#include "mtp_operations.h"

#include "usb_gadget_fct.h"

/* Decrement only by bytes accepted by the filesystem. Keep draining
 * a failed multi-packet transfer so the next command stays aligned. */
static int store_block(int fd, const unsigned char *data, int size, mtp_size *left)
{
    if (size < 0 || size > *left) return -1;
    while (size) {
        ssize_t n = write(fd, data, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        *left -= n;
        size -= n;
        data += n;
    }
    return 0;
}

uint32_t mtp_op_SendObject(mtp_ctx * ctx,MTP_PACKET_HEADER * mtp_packet_hdr, int * size,uint32_t * ret_params, int * ret_params_size)
{
	uint32_t response_code;
	fs_entry * entry;
	unsigned char * tmp_ptr;
	int file;
	int flags;
	mode_t mode;
	int sz;

	if(!ctx->fs_db)
		return MTP_RESPONSE_SESSION_NOT_OPEN;

	if( pthread_mutex_lock( &ctx->inotify_mutex ) )
		return MTP_RESPONSE_GENERAL_ERROR;

	response_code = MTP_RESPONSE_GENERAL_ERROR;

	if( mtp_packet_hdr->code == MTP_OPERATION_SEND_PARTIAL_OBJECT && mtp_packet_hdr->operation == MTP_CONTAINER_TYPE_COMMAND )
	{
		ctx->SendObjInfoHandle = peek(mtp_packet_hdr, sizeof(MTP_PACKET_HEADER), 4);         // Get param 1 - Object handle
		ctx->SendObjInfoOffset = peek64(mtp_packet_hdr, sizeof(MTP_PACKET_HEADER) + 4, 8);   // Get param 2 - Offset in bytes
		ctx->SendObjInfoSize = peek(mtp_packet_hdr, sizeof(MTP_PACKET_HEADER) + 12, 4);      // Get param 3 - Max size in bytes
	}

	if( ctx->SendObjInfoHandle != 0xFFFFFFFF )
	{
		switch(mtp_packet_hdr->operation)
		{
			case MTP_CONTAINER_TYPE_DATA:
				entry = get_entry_by_handle(ctx->fs_db, ctx->SendObjInfoHandle);
				if(entry)
				{
					response_code = MTP_RESPONSE_GENERAL_ERROR;

					if( check_handle_access( ctx, entry, 0x00000000, 1, &response_code) )
					{
						pthread_mutex_unlock( &ctx->inotify_mutex );

						return response_code;
					}

					if( mtp_packet_hdr->code == MTP_OPERATION_SEND_PARTIAL_OBJECT )
					{
						flags = O_RDWR | O_LARGEFILE;
						mode = 0;
					}
					else
					{
						flags = O_WRONLY | O_NOFOLLOW | O_LARGEFILE;
						mode = S_IRUSR | S_IWUSR | S_IRGRP | S_IWGRP | S_IROTH | S_IWOTH;
					}

					file = entry_open(ctx->fs_db, entry, flags, mode);

					if( file != -1 )
					{
                        int partial = mtp_packet_hdr->code == MTP_OPERATION_SEND_PARTIAL_OBJECT;
                        mtp_size expected = ctx->SendObjInfoSize;
                        mtp_size pending = expected;
                        int full = *size == ctx->usb_rd_buffer_max_size;
                        struct stat st;
                        int failed = *size < (int)sizeof(MTP_PACKET_HEADER) || expected < 0 ||
                                     fstat(file, &st) || !S_ISREG(st.st_mode);
                        if (!failed && !partial)
                            failed = st.st_size != 0 || ctx->send_device != st.st_dev ||
                                     ctx->send_inode != st.st_ino;
                        if (!failed && lseek64(file, ctx->SendObjInfoOffset, SEEK_SET) < 0)
                            failed = 1;
                        ctx->transferring_file_data = 1;
                        sz = *size - (int)sizeof(MTP_PACKET_HEADER);
                        tmp_ptr = (unsigned char *)mtp_packet_hdr + sizeof(MTP_PACKET_HEADER);
                        if (!failed && !ctx->cancel_req &&
                            store_block(file, tmp_ptr, sz, &ctx->SendObjInfoSize))
                            failed = 1;

                        /* Some hosts send the header separately. An incomplete
                         * short data packet otherwise ends the USB transfer. */
                        if ((!sz || partial) && expected) full = 1;
                        pending -= sz;
                        while (full && !ctx->cancel_req && pending > 0) {
                            sz = read_usb(ctx->usb_ctx, ctx->rdbuffer2, ctx->usb_rd_buffer_max_size);
                            if (sz < 0 && errno == EINTR) continue;
                            if (sz <= 0) { failed = 1; break; }
                            full = sz == ctx->usb_rd_buffer_max_size;
                            pending -= sz;
                            if (!failed && store_block(file, ctx->rdbuffer2, sz, &ctx->SendObjInfoSize))
                                failed = 1;
                        }
                        if (ctx->SendObjInfoSize || fsync(file)) failed = 1;
                        if (fstat(file, &st)) failed = 1;
                        else {
                            entry->size = st.st_size;
                            if (!partial && entry->size != expected) failed = 1;
                        }
                        ctx->transferring_file_data = 0;
                        if (!partial) {
                            if (entry_close(ctx->fs_db, entry)) failed = 1;
                            ctx->SendObjInfoHandle = 0xFFFFFFFF;
                        }

                        if(ctx->cancel_req)
						{
							ctx->cancel_req = 0;

							pthread_mutex_unlock( &ctx->inotify_mutex );

							return MTP_RESPONSE_NO_RESPONSE;
						}

						response_code = failed ? MTP_RESPONSE_INCOMPLETE_TRANSFER : MTP_RESPONSE_OK;
					}
				}
				else
				{
					response_code = MTP_RESPONSE_INVALID_OBJECT_HANDLE;
				}
			break;
			case MTP_CONTAINER_TYPE_COMMAND:
				PRINT_DEBUG("SEND_OBJECT : Handle 0x%.8x, Offset 0x%"SIZEHEX", Size 0x%"SIZEHEX,ctx->SendObjInfoHandle,ctx->SendObjInfoOffset,ctx->SendObjInfoSize);

				if( check_handle_access( ctx, NULL, ctx->SendObjInfoHandle, 1, &response_code) )
				{
					pthread_mutex_unlock( &ctx->inotify_mutex );

					return response_code;
				}

				// no response to send, wait for the data...
				response_code = MTP_RESPONSE_NO_RESPONSE;
			break;
			default:
			break;
		}
	}
	else
	{
		PRINT_WARN("MTP_OPERATION_SEND_OBJECT ! : Invalid Handle (0x%.8X)", ctx->SendObjInfoHandle);

		response_code = MTP_RESPONSE_INVALID_OBJECT_HANDLE;
	}

	if( pthread_mutex_unlock( &ctx->inotify_mutex ) )
	{
		response_code = MTP_RESPONSE_GENERAL_ERROR;
	}

	return response_code;
}
