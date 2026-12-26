#!/bin/sh
# WipEout XL for BananaOS on the RG DS Plus: everything is in wipeoutxl/ (launch.sh)
exec sh "$(cd "$(dirname "$0")" && pwd)/wipeoutxl/launch.sh" "$@"
