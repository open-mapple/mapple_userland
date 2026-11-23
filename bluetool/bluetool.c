/*
 * bluetool.dylib: the service com.apple.BlueTool answered from inside the real BlueTool, which launchd starts (the kernel
 * puts this library into /usr/sbin/BlueTool with mp_bluetool=1). BlueTool's own boot script would bring up a Broadcom
 * chip with a firmware this phone has not got; the controller here is the MT6631's, which the kernel brings up
 * (mp_bt_steps). bluetoothd's request ({"script": "boot" or "init", ...}) gets success, the chip's maker and firmware.
 * After xnu-kernel-mtk-helio's bluetool_serves (github.com/oosexgang/xnu-kernel-mtk-helio, commit 5f2b69b, wryzzew; MIT).
 * BlueTool's own main never runs: the constructor does not return.
 */
#include <dispatch/dispatch.h>
#include <os/log.h>
#include <stdlib.h>
#include <string.h>
#include <xpc/xpc.h>

void bluetool_answer(xpc_object_t reply);

/* the SDK marks it macOS-only; libxpc has it on iOS, and launchd's services are made with it there too */
extern xpc_connection_t listen_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags)
    __asm__("_xpc_connection_create_mach_service");

void
bluetool_answer(xpc_object_t reply)
{
	xpc_dictionary_set_int64(reply, "result", 0);
	xpc_dictionary_set_int64(reply, "manufacturer", 15);
	xpc_dictionary_set_string(reply, "firmware", "MT6631");
	xpc_dictionary_set_string(reply, "output", "");
}

static void
serve(void)
{
	xpc_connection_t listener = listen_mach_service("com.apple.BlueTool", NULL,
	    XPC_CONNECTION_MACH_SERVICE_LISTENER);

	os_log(OS_LOG_DEFAULT, "bluetool: com.apple.BlueTool answered here");
	xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
		if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) {
			return;
		}
		xpc_connection_set_event_handler(peer, ^(xpc_object_t message) {
			if (xpc_get_type(message) != XPC_TYPE_DICTIONARY) {
				return;
			}
			char *text = xpc_copy_description(message);
			os_log(OS_LOG_DEFAULT, "bluetool: asked %{public}s", text != NULL ? text : "?");
			free(text);
			xpc_object_t reply = xpc_dictionary_create_reply(message);
			if (reply != NULL) {
				bluetool_answer(reply);
				xpc_connection_send_message(peer, reply);
				xpc_release(reply);
			}
		});
		xpc_connection_resume(peer);
	});
	xpc_connection_resume(listener);
	dispatch_main();
}

#ifndef BLUETOOL_TEST
__attribute__((constructor))
static void
start(void)
{
	const char *name = getprogname();

	if (name != NULL && strcmp(name, "BlueTool") == 0) {
		serve();
	}
}
#endif
