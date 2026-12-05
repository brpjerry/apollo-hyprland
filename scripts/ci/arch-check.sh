#!/usr/bin/env bash
set -euo pipefail

if [[ "$(id -u)" -eq 0 ]]; then
  echo "arch-check.sh must run as an unprivileged user" >&2
  exit 1
fi

set +e
output="$(sunshine --version 2>&1)"
rc=$?
set -e

printf '%s\n' "$output"
if (( rc != 0 )); then
  echo "sunshine --version failed with exit code ${rc}" >&2
  exit "$rc"
fi
if ! grep -Fq 'Apollo version: ' <<< "$output"; then
  echo "sunshine --version did not report an Apollo version" >&2
  exit 1
fi
