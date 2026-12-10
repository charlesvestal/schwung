#!/bin/sh
# Builds tarballs of the service test module for the device check. Not shipped.
#
#   ./pack.sh            -> service-test-module.tar.gz (declares the service)
#   ./pack.sh noservice  -> the same module without the service block; install
#                           this first, then the normal one, to see an update
#                           that adds a service arrive switched off.
#
# Install either through the manager: Modules -> Install custom -> tarball.
set -e
here=$(cd "$(dirname "$0")" && pwd)
out=${OUT:-$PWD}
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
mkdir "$stage/service-test"
cp "$here/service.sh" "$stage/service-test/"
if [ "$1" = noservice ]; then
    grep -v '"service"' "$here/module.json" | sed 's/"utility",/"utility"/' \
        > "$stage/service-test/module.json"
    name=service-test-noservice-module.tar.gz
else
    cp "$here/module.json" "$stage/service-test/"
    name=service-test-module.tar.gz
fi
COPYFILE_DISABLE=1 tar -czf "$out/$name" -C "$stage" service-test
echo "$out/$name"
