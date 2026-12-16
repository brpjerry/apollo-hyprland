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

# The user unit and the desktop entry that starts it must agree on the unit's name.
unit_dir=/usr/lib/systemd/user
if [[ ! -f "${unit_dir}/sunshine.service" ]]; then
  echo "the package does not install ${unit_dir}/sunshine.service" >&2
  exit 1
fi
desktop=/usr/share/applications/dev.lizardbyte.app.Sunshine.desktop
desktop_unit="$(sed -n 's/^Exec=.*systemctl start --user \([^ ]*\)$/\1/p' "$desktop" | head -n 1)"
if [[ -z "$desktop_unit" || ! -f "${unit_dir}/${desktop_unit%.service}.service" ]]; then
  echo "${desktop} starts '${desktop_unit}', which is not an installed user unit" >&2
  exit 1
fi
