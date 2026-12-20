#!/usr/bin/env sh
set -eu

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
mode=${1:-all}
case "$mode" in
  all|--schema-only) ;;
  *) echo "usage: $0 [--schema-only]" >&2; exit 2 ;;
esac

python3 "$repo_dir/scripts/generate_flova_link_vectors.py" --check

if [ "$mode" = all ]; then
  "$repo_dir/scripts/check_flova_link_hot_path.sh"
  "$repo_dir/scripts/check_passive_esp_ownership.sh"
  rc=0
  rg -n 'HeapSelect' "$repo_dir/packages/flova-esp8266/include/FlovaEsp8266Platform.h" || rc=$?
  if [ "$rc" -eq 0 ]; then
    echo "ESP8266 transport must use the stock DRAM allocator" >&2
    exit 1
  elif [ "$rc" -ne 1 ]; then
    echo "error: ripgrep failed (exit $rc) while checking HeapSelect" >&2
    exit 2
  fi
fi
echo "Flova Link contract checks passed"
