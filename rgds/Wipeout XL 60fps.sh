#!/bin/sh
# WipEout XL at 60 pictures a second and 1x scale: everything is in wipeoutxl/ (launch-60fps.sh)
exec sh "$(cd "$(dirname "$0")" && pwd)/wipeoutxl/launch-60fps.sh" "$@"
