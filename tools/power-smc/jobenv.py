#!/usr/bin/env python3
"""Put MapplePLBasicSMCTrial.dylib into powerlogHelperd only, through its job in iOS's launchd job cache.
  jobenv.py IN.plist OUT.plist
IN is /System/Library/xpc/launchd.plist from the phone. OUT is the same with two variables added to
com.apple.powerlogHelperd's EnvironmentVariables (the job's own ones kept); no other job changes. Rollback: push IN back.
"""
import plistlib
import sys

LABEL = 'com.apple.powerlogHelperd'
ADD = {'DYLD_INSERT_LIBRARIES': '/usr/lib/mapple/MapplePLBasicSMCTrial.dylib', 'MAPPLE_PL_BASIC_SMC_OFF': '1'}


def edit(plist):
    jobs = [job for job in plist['LaunchDaemons'].values() if job.get('Label') == LABEL]
    if len(jobs) != 1:
        raise ValueError('%d jobs labelled %s' % (len(jobs), LABEL))
    env = jobs[0].setdefault('EnvironmentVariables', {})
    if 'DYLD_INSERT_LIBRARIES' in env and env['DYLD_INSERT_LIBRARIES'] != ADD['DYLD_INSERT_LIBRARIES']:
        raise ValueError('%s already inserts %s' % (LABEL, env['DYLD_INSERT_LIBRARIES']))
    env.update(ADD)
    return plist


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    with open(sys.argv[1], 'rb') as f:
        before = plistlib.load(f)
    with open(sys.argv[1], 'rb') as f:
        after = edit(plistlib.load(f))
    with open(sys.argv[2], 'wb') as f:
        plistlib.dump(after, f, fmt=plistlib.FMT_BINARY)
    with open(sys.argv[2], 'rb') as f:
        check = plistlib.load(f)
    changed = [k for k in check['LaunchDaemons'] if check['LaunchDaemons'][k] != before['LaunchDaemons'].get(k)]
    assert len(changed) == 1 and check['LaunchDaemons'][changed[0]]['Label'] == LABEL
    assert check['LaunchDaemons'].keys() == before['LaunchDaemons'].keys()
    print('%s: %s environment %s' % (sys.argv[2], LABEL, sorted(check['LaunchDaemons'][changed[0]]['EnvironmentVariables'])))


if __name__ == '__main__':
    main()
