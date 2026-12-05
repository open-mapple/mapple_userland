/*
 * MapplePLBasicSMCTrial.dylib, a one-process diagnostic for powerlogHelperd on 22H374: +[PLSMCAgent supportsBasicSMC]
 * answers false, so PLSMCAgent's init returns nil before it calls libSMC (weak-linked, absent from this root: its stubs
 * are 0 and the helper faults at pc 0). Loaded through the job's own environment (DYLD_INSERT_LIBRARIES and
 * MAPPLE_PL_BASIC_SMC_OFF=1); it does nothing unless the process, the OS build and the method's types all match.
 * One line in the log says whether it was installed.
 */
#include <objc/runtime.h>
#include <os/log.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include "gate.h"

static bool unsupported_basic_smc(id object, SEL selector)
{
    (void)object;
    (void)selector;
    return false;
}
static bool install_trial(Class cls)
{
    bool done = false;
    if (!cls) return false;
    Class meta = object_getClass(cls);
    SEL sel = sel_registerName("supportsBasicSMC");
    /* An inherited implementation would affect a wider set of callers. */
    unsigned count = 0;
    Method *methods = class_copyMethodList(meta,&count);
    for (unsigned i=0; methods && i<count; i++) {
        Method m = methods[i];
        if (!sel_isEqual(method_getName(m),sel)) continue;
        char *r=method_copyReturnType(m), *a=method_copyArgumentType(m,0),
             *b=method_copyArgumentType(m,1);
        bool match = mapple_smc_signature(r,method_getNumberOfArguments(m),a,b);
        free(r); free(a); free(b);
        if (match) {
            method_setImplementation(m,(IMP)unsupported_basic_smc);
            done = true;
        }
        break;
    }
    free(methods);
    return done;
}

__attribute__((constructor))
static void start_trial(void)
{
    char build[64] = {0};
    size_t size = sizeof build;
    if (sysctlbyname("kern.osversion",build,&size,NULL,0) || size == 0 ||
        size > sizeof build || build[size-1] != 0 ||
        !mapple_smc_trial(getenv("MAPPLE_PL_BASIC_SMC_OFF"),build,getprogname())) {
        os_log(OS_LOG_DEFAULT, "MapplePLBasicSMCTrial: skipped (process, build or switch)");
        return;
    }
    Class cls = objc_lookUpClass("PLSMCAgent");
    os_log(OS_LOG_DEFAULT, "MapplePLBasicSMCTrial: %{public}s", !cls ? "skipped (no class)" :
        install_trial(cls) ? "installed" : "skipped (method)");
}
