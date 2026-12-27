"""Atomic exchange for two signed development bundles under build/. Never touches /Applications."""
import argparse
import ctypes
import hashlib
import os
from pathlib import Path
import subprocess as sp
import tempfile

root = Path(__file__).resolve().parents[2]
build = root / 'build'
live = build / 'g4/MiDisplay.app'
stage = build / 'g4stage/MiDisplay.app'
rename = ctypes.CDLL(None, use_errno=True).renamex_np
rename.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint]
rename.restype = ctypes.c_int


def verify(path):
    if path.resolve() != path or build not in path.parents:
        raise ValueError('expected a local development bundle')
    sp.run(['codesign', '--verify', '--deep', '--strict', path], check=True)
    result = sp.check_output(['codesign', '-dr', '-', path], stderr=sp.STDOUT)
    dr = next(x for x in result.splitlines() if x.startswith(b'designated =>'))
    if b'identifier "com.midisplay.app"' not in dr or b'cdhash' in dr:
        raise ValueError('unstable DR')
    binary = path / 'Contents/MacOS/MiDisplay'
    if sp.check_output(['lipo', '-archs', binary]).strip() != b'arm64':
        raise ValueError('expected arm64 only')
    return dr, hashlib.sha256(binary.read_bytes()).digest()


def exchange(a, b):
    # Darwin sys/stdio.h RENAME_SWAP. No gap with a missing .app.
    if rename(os.fsencode(a), os.fsencode(b), 2):
        code = ctypes.get_errno()
        raise OSError(code, os.strerror(code))


def replace(old, new, *, inject_failure=False):
    previous, expected = verify(old), verify(new)
    if previous[0] != expected[0]:
        raise ValueError('signing requirement changed')
    exchange(old, new)
    try:
        if verify(old) != expected or verify(new) != previous:
            raise ValueError('post-swap verification mismatch')
        if inject_failure:
            raise InterruptedError('rehearsal')
    except BaseException:
        exchange(old, new)
        if verify(old) != previous:
            raise RuntimeError('rollback mismatch')
        raise


def rehearse():
    with tempfile.TemporaryDirectory(dir=build) as directory:
        a, b = (Path(directory) / name for name in ('before.app', 'after.app'))
        sp.run(['ditto', live, a], check=True)
        sp.run(['ditto', stage, b], check=True)
        try:
            replace(a, b, inject_failure=True)
        except InterruptedError as exc:
            if str(exc) != 'rehearsal':
                raise
        else:
            raise RuntimeError('failure path not reached')
        print('PASS rollback after injected failure')
        replace(a, b)
        print('PASS signed update and retained backup')


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--apply', action='store_true')
    options = parser.parse_args()
    if options.apply:
        if sp.run(['pgrep', '-x', 'MiDisplay'], stdout=sp.DEVNULL).returncode != 1:
            raise RuntimeError('quit running client first')
        replace(live, stage)
        print('PASS exchanged GPUI development builds')
    else:
        rehearse()
