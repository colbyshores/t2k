#!/usr/bin/env bash
# check_ca_bundle.sh -- every endpoint the updater talks to must verify against
# the embedded bundle (include/3ds_updater/updater_ca.h), on the host, with
# OpenSSL. Pass host names to check others; the default list is MDK's endpoints
# and the hosts their downloads redirect to.
#   tools/check_ca_bundle.sh [host...]
set -uo pipefail
HERE=$(cd "$(dirname "$0")/.." && pwd)
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
# The PEM out of the C string literals (between the array and its ';').
sed -n '/UPDATER_CA_BUNDLE_PEM\[\] =/,/^;/p' "$HERE/include/3ds_updater/updater_ca.h" |
    grep -o '"[^"]*"' | sed 's/^"//; s/"$//; s/\\n$//' > "$TMP/bundle.pem"
n=$(grep -c 'BEGIN CERTIFICATE' "$TMP/bundle.pem")
hosts=("$@")
[ ${#hosts[@]} -gt 0 ] || hosts=(archive.org ia801505.us.archive.org api.github.com github.com
                                  release-assets.githubusercontent.com objects.githubusercontent.com)
fail=0
for h in "${hosts[@]}"; do
    # TLS 1.2: the console's mbedtls (2.28) speaks nothing newer, so the chain a
    # host serves over 1.2 is the one that must verify.
    out=$(echo | timeout 30 openssl s_client -tls1_2 -connect "$h:443" -servername "$h" \
          -CAfile "$TMP/bundle.pem" -verify_return_error 2>&1)
    if echo "$out" | grep -q 'Verify return code: 0 (ok)'; then
        echo "ok    $h"
    else
        echo "FAIL  $h: $(echo "$out" | grep -m1 -E 'Verify return code|verify error' || echo 'no answer')"
        fail=1
    fi
done
echo "check_ca_bundle: $n roots, ${#hosts[@]} hosts, $([ $fail = 0 ] && echo all verified || echo FAILED)"
exit $fail
