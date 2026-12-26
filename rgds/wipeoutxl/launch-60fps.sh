#!/bin/sh
# WipEout XL at 60 pictures a second (in-between pictures) and 1x scale: launch.sh with two settings overridden
RGDS_60FPS=1 exec sh "$(cd "$(dirname "$0")" && pwd)/launch.sh" "$@"
