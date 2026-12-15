#!/usr/bin/env python3
"""Compile supported repository examples, excluding private smoke/test firmware."""
import argparse
import configparser
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--shard', type=int, default=0)
parser.add_argument('--shards', type=int, default=1)
args = parser.parse_args()
if not 0 <= args.shard < args.shards:
    parser.error('shard must be between 0 and shards - 1')

root = Path(__file__).resolve().parents[1]
config = configparser.ConfigParser(interpolation=None)
config.read(root / 'platformio.ini')
environments = [section[4:] for section in config.sections()
                if section.startswith('env:') and
                ('../examples/' in config[section].get('build_src_filter', ''))]
folders = ['moisture-controller', 'moisture-controller-esp32']
selected = environments[args.shard::args.shards]
if selected:
    subprocess.run(['pio', 'run', *[item for env in selected for item in ['-e', env]]], cwd=root, check=True)
for index, folder in enumerate(folders, start=len(environments)):
    if index % args.shards == args.shard:
        subprocess.run(['pio', 'run', '--project-dir', str(root / 'examples' / folder)], check=True)

# Check the binaries on the runner that built them.
for target in ['esp32-touch-test-ble', 'esp8266-touch-test-ota']:
    if target in selected:
        subprocess.run(['scripts/check_esp8266_stack_usage.py', target], cwd=root, check=True)
for target in ['firmware-esp32', 'firmware-esp8266']:
    if target not in environments:
        parser.error(f'missing required example: {target}')
    if target in selected:
        subprocess.run(['python3', 'scripts/check_flova_memory.py', target], cwd=root, check=True)
        if target == 'firmware-esp8266':
            subprocess.run(['python3', 'scripts/check_flova_memory.py', '--stock-dram', target], cwd=root, check=True)
        subprocess.run(['scripts/check_esp8266_stack_usage.py', target], cwd=root, check=True)
