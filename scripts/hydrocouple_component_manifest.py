#!/usr/bin/env python3
"""Write the HydroCouple Registry manifest of the engine's HydroCouple component for a release.

Reads every component archive under a folder (openswmm-engine-hydrocouple-component-*.zip, one
per platform), checks that all of them carry the same manifest, and writes that manifest with
one `artifacts` entry per archive: its address in the release, SHA-256, size, platform,
processor and toolchain. The registry reads the result from the release as
<id>.hydrocouple-component.json.

    hydrocouple_component_manifest.py --archives dist \\
        --url-base https://github.com/HydroCouple/openswmm.engine/releases/download/v6.0.0 \\
        --output dist/manifest
"""
from pathlib import Path
import argparse, hashlib, json, sys, zipfile

PLATFORMS = {'linux', 'macos', 'windows'}
PROCESSORS = {'x86_64', 'arm64'}

parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
parser.add_argument('--archives', type=Path, required=True, help='folder searched for the archives')
parser.add_argument('--url-base', required=True, help='address the release serves its files under')
parser.add_argument('--output', type=Path, required=True, help='folder the manifest is written to')
args = parser.parse_args()

archives = sorted(args.archives.rglob('openswmm-engine-hydrocouple-component-*.zip'), key=lambda p: p.name)
if not archives:
    sys.exit(f'No component archive under {args.archives}')
manifest, first, artifacts = None, None, []
for archive in archives:
    with zipfile.ZipFile(archive) as package:
        inside = json.loads(package.read('hydrocouple-component.json'))
        toolchain = json.loads(package.read('engine-abi.json'))['compatibility']['toolchain']
    if manifest is None:
        manifest, first = inside, archive
    elif inside != manifest:
        sys.exit(f'{archive.name} and {first.name} carry different manifests')
    # The toolchain piece of the engine's compatibility key starts with platform and processor.
    platform, processor = toolchain.split('-')[:2]
    if platform not in PLATFORMS or processor not in PROCESSORS:
        sys.exit(f'{archive.name}: cannot tell platform and processor from the toolchain "{toolchain}"')
    if any((a['platform'], a['arch']) == (platform, processor) for a in artifacts):
        sys.exit(f'{archive.name}: a second archive for {platform} {processor}')
    artifacts.append({'platform': platform, 'arch': processor,
                      'url': f"{args.url_base.rstrip('/')}/{archive.name}",
                      'sha256': hashlib.sha256(archive.read_bytes()).hexdigest(),
                      'size': archive.stat().st_size, 'toolchain': toolchain})

parts = [part for part in manifest['parts'] if part['kind'] == 'model-component']
if len(parts) != 1:
    sys.exit('The manifest must describe one model component')
parts[0]['artifacts'] = artifacts
args.output.mkdir(parents=True, exist_ok=True)
target = args.output / f"{manifest['id']}.hydrocouple-component.json"
target.write_text(json.dumps(manifest, indent=2) + '\n')
print(f'{target}: {manifest["id"]} {manifest["version"]}')
for artifact in artifacts:
    print(f"  {artifact['platform']} {artifact['arch']} {artifact['toolchain']} {artifact['size']} bytes")
