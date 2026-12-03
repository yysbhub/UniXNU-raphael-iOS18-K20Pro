#!/usr/bin/env bash
# Stage the raphael Camera Stage C1a probe (patch 0305 registers and calls it).
# Inert unless the boot argument raphael_cam=1 is given.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
test -f bsd/conf/files
test -d bsd/dev
test -d bsd/sys
install -m 0644 "$here/raphael_cam.c" bsd/dev/
install -m 0644 "$here/raphael_cam.h" bsd/sys/
