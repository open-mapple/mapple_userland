#ifndef MAPPLE_SMC_GATE_H
#define MAPPLE_SMC_GATE_H
#include <stdbool.h>
#include <string.h>

/* Input strings are process-local build metadata, never emitted. */
static inline bool mapple_smc_trial(const char *enable, const char *build,
                                    const char *program)
{
    return enable && !strcmp(enable,"1") && build && !strcmp(build,"22H374") &&
           program && !strcmp(program,"powerlogHelperd");
}

static inline bool mapple_smc_signature(const char *result, unsigned nargs,
                                        const char *receiver, const char *selector)
{
    return nargs == 2 && result && !strcmp(result,"B") &&
           receiver && (!strcmp(receiver,"@") || !strcmp(receiver,"#")) &&
           selector && !strcmp(selector,":");
}
#endif
