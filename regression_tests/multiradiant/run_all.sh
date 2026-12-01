#!/bin/bash
# Runs every multiradiant test. Needs an X display (e.g. xvfb-run -a ./run_all.sh). See README.md.
cd "$(dirname "$0")" || exit 1
python3 gen_maps.py || exit 1
fail=0
for t in test_ownership_undo.py test_reconnect_restore.py test_patches_three_mappers.py test_save_as.py test_latency_races.py; do
    echo "=== $t"
    python3 "$t" | grep -E "FAIL|checks,|exit codes" 
    [ "${PIPESTATUS[0]}" = 0 ] || fail=1
done
exit $fail
