#!/bin/sh
# MESHtop: make a map pack for your area (Linux). It asks where and how many miles.
# Needs: sudo apt install libopengl0 xvfb
cd "$(dirname "$0")" || exit 1
exec ./make-map-pack.sh --ask "$@"
