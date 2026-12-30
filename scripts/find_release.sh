#!/bin/bash
# For the release workflow: which OpenWrt release needs a package?
# Usage: find_release.sh [VERSION]      (default: the newest stable release)
# Needs GH_TOKEN and GITHUB_REPOSITORY. Writes key=value lines to GITHUB_OUTPUT.
set -euo pipefail
here=$(cd "$(dirname "$0")/.." && pwd); out=${GITHUB_OUTPUT:-/dev/stdout}
# releases with another kernel series can need changes: published as pre-release
proven=25.12
stable=$(curl -fsSL --retry 3 https://downloads.openwrt.org/.versions.json | jq -r .stable_version)
version=${1:-$stable}
[[ $version =~ ^[0-9]{2}\.[0-9]{2}\.[0-9]+(-rc[0-9]+)?$ ]] || { echo "not an OpenWrt version: $version" >&2; exit 1; }
rev=$(sed -n 's/^PKG_RELEASE:=//p' "$here/firmware/qca8337-hnat/Makefile")
tag=v$version-$rev
tags=$(gh release list -R "$GITHUB_REPOSITORY" --limit 200 --json tagName --jq '.[].tagName')
build=true
if grep -qxF "$tag" <<<"$tags"; then
	echo "$tag is already published"; build=false
else
	sums=$(curl -fsSL --retry 3 "https://downloads.openwrt.org/releases/$version/targets/ath79/generic/sha256sums" || :)
	if ! grep -q 'archer-c7-v5-squashfs-sysupgrade.bin$' <<<"$sums" || ! grep -q '\*openwrt-sdk-' <<<"$sums"; then
		echo "$version is not complete on the download server yet"; build=false
	fi
fi
flags=; [[ $version == "$proven".* && $version != *-rc* ]] || flags=--prerelease
[ "$version" = "$stable" ] || flags="$flags --latest=false"
{ echo "version=$version"; echo "tag=$tag"; echo "build=$build"; echo "flags=$flags"; } >>"$out"
