#!/usr/bin/env bash
set -euo pipefail

if [[ "$(id -u)" -eq 0 ]]; then
  echo "arch-check.sh must run as an unprivileged user" >&2
  exit 1
fi

output="$(sunshine --version 2>&1)"
echo "sunshine --version: ${output}"
if [[ -z "$output" ]]; then
  echo "sunshine --version produced empty output" >&2
  exit 1
fi
