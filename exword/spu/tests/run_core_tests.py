#!/usr/bin/env python3
"""Run the ROM-free core regressions against a packaged native library."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--library', type=Path, required=True)
    parser.add_argument('--out', type=Path, required=True)
    args = parser.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, SPU_CORE_LIBRARY=str(args.library.resolve()))
    tests = Path(__file__).resolve().parent

    def run(script, name, *extra):
        report = args.out / (name + '.json')
        subprocess.run([sys.executable, str(tests / script), *extra,
                        '--out', str(report.resolve())], env=env, check=True)
        return json.loads(report.read_text())

    assert run('test_native_timing.py', 'timing')['passed']
    assert run('test_audio_control.py', 'audio-control')['passed']
    assert run('test_fsi_register_irq.py', 'fsi-register-irq')['passed']
    assert run('test_dma.py', 'dma')['passed'] == 7
    for mode in ('alu', 'mac', 'move', 'mixed'):
        result = run('test_native_diff.py', mode, '--mode', mode, '--cases', '3000')
        assert result['passed'] == result['cases'] == 3000
        assert result['skipped'] == result['failed'] == 0
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
