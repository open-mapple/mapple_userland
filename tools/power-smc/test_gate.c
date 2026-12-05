#include "gate.h"
#include <assert.h>
#include <stdio.h>
int main(void)
{
    const char *opts[] = {NULL,"","0","01","1"};
    const char *builds[] = {NULL,"22H375","22H374"};
    const char *progs[] = {NULL,"PerfPowerServices","powerlogHelperd"};
    for (int i=0;i<5;i++) for (int j=0;j<3;j++) for(int k=0;k<3;k++)
        assert(mapple_smc_trial(opts[i],builds[j],progs[k]) == (i==4 && j==2 && k==2));
    assert(mapple_smc_signature("B",2,"@",":"));
    assert(mapple_smc_signature("B",2,"#",":"));
    assert(!mapple_smc_signature("i",2,"@",":"));
    assert(!mapple_smc_signature("B",3,"@",":"));
    assert(!mapple_smc_signature("B",2,"^v",":"));
    assert(!mapple_smc_signature("B",2,"@","@"));
    assert(!mapple_smc_signature(NULL,2,"@",":"));
    puts("PASS: 45 scope cases and 7 method signatures");
}
