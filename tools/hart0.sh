#!/bin/zsh
# Build beat-hart0 (hart0/) with ESP-IDF v6.1, used as it is (never patched).
#   zsh tools/hart0.sh            -> hart0/build/
# The activation script is not set -e clean: source it first.
. "$HOME/.espressif/tools/activate_idf_v6.1.sh" >/dev/null 2>&1
set -eu
cd "$(dirname "$0")/../hart0"
# idf.py ignores a changed sdkconfig.defaults: start from the defaults each time.
rm -f sdkconfig
idf.py build 2>&1 | tail -25
