/* bluetool.c on the Mac: the answer bluetoothd gets. cc -DBLUETOOL_TEST bluetool/bluetool_test.c -o t && ./t */
#include "bluetool.c"
#include <assert.h>
#include <stdio.h>

int
main(void)
{
	xpc_object_t r = xpc_dictionary_create(NULL, NULL, 0);
	bluetool_answer(r);
	assert(xpc_dictionary_get_int64(r, "result") == 0);
	assert(xpc_dictionary_get_int64(r, "manufacturer") == 15);
	assert(!strcmp(xpc_dictionary_get_string(r, "firmware"), "MT6631"));
	assert(!strcmp(xpc_dictionary_get_string(r, "output"), ""));
	assert(xpc_dictionary_get_count(r) == 4);
	(void)serve;
	printf("bluetool_test: ok\n");
	return 0;
}
