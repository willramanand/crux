#!/usr/bin/env bash
set -euo pipefail
repo_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
tools_dir="$repo_dir/build-linux-tools"
mkdir -p "$tools_dir/packages" "$tools_dir/root"
cd "$tools_dir/packages"
version="$(dpkg-query -W -f='${Version}' clang-23)"
apt-get download "clang-tidy-23=$version" "clang-format-23=$version"
for package in ./*.deb; do
  dpkg-deb -x "$package" "$tools_dir/root"
done
"$tools_dir/root/usr/bin/clang-format-23" --version
"$tools_dir/root/usr/bin/clang-tidy-23" --version
