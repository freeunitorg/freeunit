/* SPDX-License-Identifier: Apache-2.0 */

/*
 * A libunit-wasm guest whose request_init hook sends the whole response
 * and ends it.  The host must not use the request after that.
 */

#include <stdlib.h>
#include <string.h>

#include "unit/unit-wasm.h"

static u8 *shared_buf;

/* The offsets of a response are relative to this block. */
__luw_export_name("request_init_malloc_handler")
u32 request_init_malloc_handler(size_t size)
{
	shared_buf = malloc(size);

	return (u32)shared_buf;
}

__luw_export_name("luw_module_init_handler")
void luw_module_init_handler(void)
{
}

__luw_export_name("luw_module_end_handler")
void luw_module_end_handler(void)
{
}

static void
respond(const char *body)
{
	luw_ctx_t ctx;

	luw_init_ctx(&ctx, shared_buf, 4096);
	luw_http_set_response_status(LUW_HTTP_OK);
	luw_http_init_headers(&ctx, 1, 0);
	luw_http_add_header(&ctx, "Content-Type", "text/plain");
	luw_http_send_headers(&ctx);
	luw_mem_writep_data(&ctx, (const u8 *)body, strlen(body));
	luw_http_send_response(&ctx);
	luw_http_response_end();
}

__luw_export_name("luw_request_init_handler")
void luw_request_init_handler(void)
{
	respond("init\n");
}

__luw_export_name("luw_request_handler")
int luw_request_handler(u8 *addr)
{
	respond("handler\n");

	return 0;
}
