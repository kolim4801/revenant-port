#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
SELF_DIR=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd -P)
if [ -f "$SELF_DIR/install/revenantport-install.sh" ]; then
  exec /bin/sh "$SELF_DIR/install/revenantport-install.sh" "$@"
fi
exec /bin/sh "$SELF_DIR/tools/install/revenantport-install.sh" "$@"
