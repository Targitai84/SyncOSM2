"""Build SyncOSM for SYNC 3 with synkit3 (https://github.com/carp3/synkit3) and pack the FMods installer.
No QNX SDK, no Ford firmware. Usage:  python3 sync3/package.py PATH_TO_SYNKIT3 [VERSION]
Result: dist/SyncOSM-VERSION-sync3.zip, to be unpacked onto an empty USB stick."""
import json, re, shutil, subprocess, sys, zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent


def main():
    synkit = Path(sys.argv[1]).resolve() / 'synkit'
    version = (sys.argv[2] if len(sys.argv) > 2 else (ROOT / 'app/version.txt').read_text().strip()).removeprefix('v')
    number = re.match(r'\d+(\.\d+){0,3}', version)
    if not number or not re.fullmatch(r'[\w.-]+', version):
        sys.exit(f'"{version}" is not a version: use a tag such as v2.0.1')

    project = ROOT / 'build/sync3'                      # a synkit3 project made of src/ and Mapmaker's zlib
    shutil.rmtree(project, ignore_errors=True)
    shutil.copytree(ROOT / 'src', project / 'src', ignore=shutil.ignore_patterns('lib', '*.bat'))
    zlib = shutil.copytree(ROOT / 'map-tools/src/zlib', project / 'src/zlib')
    (project / 'synkit.json').write_text(json.dumps({
        'name': 'syncosm', 'kind': 'native',
        'flags': [f'-I{zlib}', '-Wno-literal-conversion', '-Wno-deprecated-non-prototype']}))
    subprocess.run([sys.executable, synkit, 'build', project], check=True)

    app = {f.relative_to(ROOT / 'app').as_posix(): f.read_bytes() for f in sorted((ROOT / 'app').rglob('*')) if f.is_file()}
    app['syncosm'] = (project / 'build/syncosm/syncosm').read_bytes()
    app['version.txt'] = (version + '\n').encode()
    app['uninstall.sh'] = (HERE / 'uninstall.sh').read_bytes()
    app['LICENSE.txt'] = (ROOT / 'LICENSE').read_bytes()
    out = ROOT / f'dist/SyncOSM-{version}-sync3.zip'
    out.parent.mkdir(exist_ok=True)
    with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED) as z:
        z.writestr('DONTINDX.MSA', b'')                 # tells the unit not to look for music here
        z.writestr('SyncMyMod/autoinstall.sh', (HERE / 'autoinstall.sh').read_text().replace('@VERSION@', number[0]))
        z.write(HERE / 'installer.png', 'SyncMyMod/installer.png')
        for name, data in app.items():
            z.writestr('SyncMyMod/app/' + name, data)
    print(out, out.stat().st_size // 1024, 'KB')


main()
