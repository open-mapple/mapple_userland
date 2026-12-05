#include "trial.m"
#include <Foundation/Foundation.h>
#include <assert.h>
@interface TestParent : NSObject
+ (bool)supportsBasicSMC;
+ (bool)supportsThermalSMC;
@end
@implementation TestParent
+ (bool)supportsBasicSMC { return true; }
+ (bool)supportsThermalSMC { return true; }
@end
@interface TestChild : TestParent
@end
@implementation TestChild
@end
int main(void)
{
    assert(!install_trial(Nil));
    assert(!install_trial([TestChild class]));
    assert([TestParent supportsBasicSMC] && [TestChild supportsBasicSMC]);
    assert(install_trial([TestParent class]));
    assert(![TestParent supportsBasicSMC] && [TestParent supportsThermalSMC]);
    return 0;
}
