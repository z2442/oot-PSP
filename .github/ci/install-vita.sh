#!/usr/bin/env bash
set -euo pipefail

# The prebuilt Vita libraries use the hard-float ABI. Avoid the vita_softfp snapshots.
snapshot=sdk-snapshot-20261226.1046.1
checksums="$(dirname "$0")/vita.sha256"
downloads=$(mktemp -d)
mkdir -p "${VITASDK:?}"
while read -r digest file; do
    if [[ $file == vitasdk-* ]]; then
        url="https://github.com/vitasdk/autobuilds/releases/download/$snapshot"
    else
        url=https://github.com/vitasdk/packages/releases/download/master
    fi
    curl -fsSL --retry 3 "$url/$file" -o "$downloads/$file"
    echo "$digest  $downloads/$file" | sha256sum --check
done < "$checksums"

tar -xjf "$downloads"/vitasdk-*.tar.bz2 --strip-components=1 -C "$VITASDK"
for package in "$downloads"/*.tar.xz; do
    tar -xJf "$package" -C "$VITASDK/arm-vita-eabi"
done
