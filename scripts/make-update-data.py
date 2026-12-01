#!/usr/bin/env python3
"""Creates files published with every release.

update.json describes the client package: the client reads it from
https://github.com/<repository>/releases/latest/download/update.json (BuildConfig.URI_UPDATES)
to find new versions. The format is the one of "data.json" from Dashchan-Meta.

The 2ch and 4chan forums are built into the client, so nothing else is needed in a release.
Packages of other extensions can be copied from the upstream repository with --extensions.
They are published as they are, signed by their author: the signature is compared with
the fingerprint from the upstream list.
"""

import argparse
import json
import os
import re
import subprocess
import sys
import time
import urllib.parse
import urllib.request

EXTENSIONS_URI = 'https://raw.githubusercontent.com/TrixiEther/Dashchan-Meta/master/update/data.json'


def fail(message):
    print('::error::' + message)
    sys.exit(1)


def warn(message):
    print('::warning::' + message)


def run(arguments):
    return subprocess.run(arguments, check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                          universal_newlines=True).stdout


def normalize_fingerprint(text):
    value = re.sub('[^0-9a-fA-F]', '', text or '').lower()
    return value if len(value) == 64 else None


def format_fingerprint(value):
    return ':'.join(value[i:i + 2] for i in range(0, len(value), 2)).upper()


def parse_fingerprint(text):
    """Returns SHA-256 of the first signer certificate from "apksigner verify --print-certs" output."""
    match = re.search(r'^Signer #1 certificate SHA-256 digest: *([0-9a-fA-F]{64})\s*$', text, re.M)
    return match.group(1).lower() if match else None


def parse_badging(text):
    """Returns versionCode, versionName and minSdkVersion from "aapt dump badging" output."""
    package = re.search(r"^package: .*?versionCode='(\d+)' versionName='([^']*)'", text, re.M)
    sdk = re.search(r"^sdkVersion:'(\d+)'", text, re.M)
    if not package:
        return None
    return int(package.group(1)), package.group(2), int(sdk.group(1)) if sdk else 0


def parse_gradle(text):
    code = re.search(r'^\s*versionCode\s+(\d+)\s*$', text, re.M)
    name = re.search(r"^\s*versionName\s+'([^']+)'\s*$", text, re.M)
    sdk = re.search(r'^\s*minSdkVersion\s+(\d+)\s*$', text, re.M)
    if not code or not name or not sdk:
        return None
    return int(code.group(1)), name.group(1), int(sdk.group(1))


def parse_api_versions(text):
    minimum = re.search(r'\bint MIN_VERSION = (\d+);', text)
    maximum = re.search(r'\bint MAX_VERSION = (\d+);', text)
    if not minimum or not maximum:
        return None
    return int(minimum.group(1)), int(maximum.group(1))


def read_text(path):
    with open(path, encoding='utf-8') as file:
        return file.read()


def download(uri, attempts=4):
    error = None
    for attempt in range(attempts):
        try:
            with urllib.request.urlopen(uri, timeout=60) as response:
                return response.read()
        except Exception as e:  # network errors are retried, the last one is reported
            error = e
            time.sleep(min(2 ** attempt, 10) if attempt + 1 < attempts else 0)
    raise error


def read_extensions(uri):
    """Reads the upstream list of packages, "redirect" is handled the same way the client does."""
    for _ in range(5):
        data = json.loads(download(uri).decode('utf-8'))
        redirect = data.get('redirect') if isinstance(data, dict) else None
        if not redirect:
            return uri, data
        uri = urllib.parse.urljoin(uri, redirect)
    raise ValueError('Too many redirects')


def copy_extension(name, uri, data, tools, output):
    """Returns the name of the downloaded package or None when it can't be published."""
    packages = data.get(name) if isinstance(data, dict) else None
    if not isinstance(packages, list) or not packages:
        warn('Extension "%s" is not listed in %s' % (name, uri))
        return None
    package = next((p for p in packages if p.get('title') == 'Release'), packages[0])
    fingerprint = normalize_fingerprint(package.get('fingerprint'))
    source = package.get('source')
    if not fingerprint or not source:
        warn('Extension "%s" has no fingerprint or source' % name)
        return None
    source = urllib.parse.urljoin(uri, source)
    file_name = os.path.basename(urllib.parse.urlparse(source).path)
    if not re.fullmatch(r'[A-Za-z0-9._-]+\.apk', file_name):
        warn('Extension "%s" has unexpected file name: %s' % (name, file_name))
        return None
    path = os.path.join(output, file_name)
    try:
        with open(path, 'wb') as file:
            file.write(download(source))
        actual = parse_fingerprint(run([os.path.join(tools, 'apksigner'), 'verify', '--print-certs', path]))
    except Exception as e:
        actual = None
        warn('Extension "%s" can\'t be downloaded or verified: %s' % (name, e))
    if actual != fingerprint:
        if actual:
            warn('Extension "%s" is signed with %s instead of %s' % (name, actual, fingerprint))
        if os.path.exists(path):
            os.remove(path)
        return None
    print('Extension "%s" %s: %s, %d bytes, signature is OK' %
          (name, package.get('name'), file_name, os.path.getsize(path)))
    return file_name


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--apk', required=True, help='signed release APK of the client')
    parser.add_argument('--signature', help='output of "apksigner verify --print-certs" for the APK')
    parser.add_argument('--build-tools', required=True, help='Android build tools directory')
    parser.add_argument('--repository', required=True, help='GitHub repository where releases are published')
    parser.add_argument('--output', required=True, help='directory for update.json and packages of extensions')
    parser.add_argument('--asset', default='DashchanFork-release.apk', help='name of the APK in a release')
    parser.add_argument('--tag', help='release tag, version name by default')
    parser.add_argument('--extensions', default='', help='extensions to copy, separated by comma')
    parser.add_argument('--extensions-uri', default=EXTENSIONS_URI, help='upstream list of packages')
    arguments = parser.parse_args()

    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    tools = arguments.build_tools
    if not re.fullmatch(r'[A-Za-z0-9._-]+/[A-Za-z0-9._-]+', arguments.repository):
        fail('Invalid repository: ' + arguments.repository)
    if not os.path.isfile(arguments.apk):
        fail('APK is not found: ' + arguments.apk)

    gradle = parse_gradle(read_text(os.path.join(root, 'build.gradle')))
    if not gradle:
        fail('Version is not found in build.gradle')
    try:
        badging = parse_badging(run([os.path.join(tools, 'aapt'), 'dump', 'badging', arguments.apk]))
    except Exception as e:
        badging = None
        warn('aapt failed, version is taken from build.gradle: %s' % e)
    if badging and badging[:2] != gradle[:2]:
        fail('APK is built from another version: %r in the APK, %r in build.gradle' % (badging[:2], gradle[:2]))
    version_code, version_name = gradle[:2]
    min_sdk = badging[2] if badging and badging[2] > 0 else gradle[2]

    fingerprint = None
    if arguments.signature and os.path.isfile(arguments.signature):
        fingerprint = parse_fingerprint(read_text(arguments.signature))
    if not fingerprint:
        try:
            fingerprint = parse_fingerprint(run([os.path.join(tools, 'apksigner'), 'verify', '--print-certs',
                                                 arguments.apk]))
        except Exception as e:
            warn('apksigner failed: %s' % e)
    if not fingerprint:
        fail('Signing certificate of the APK is not found')

    api_versions = parse_api_versions(read_text(os.path.join(root, 'src/chan/content/ChanManager.java')))
    if not api_versions:
        fail('API versions are not found in ChanManager.java')

    tag = arguments.tag or version_name
    if not re.fullmatch(r'[A-Za-z0-9._-]+', tag) or not re.fullmatch(r'[A-Za-z0-9._-]+', arguments.asset):
        fail('Invalid tag or asset name')
    data = {
        'meta': {
            'repository': 'DashchanFork releases (%s)' % arguments.repository,
        },
        'client': [
            {
                'title': 'Release',
                'name': version_name,
                'code': version_code,
                'minVersion': api_versions[0],
                'maxVersion': api_versions[1],
                'minSdk': min_sdk,
                'length': os.path.getsize(arguments.apk),
                'source': '//github.com/%s/releases/download/%s/%s' % (arguments.repository, tag, arguments.asset),
                'fingerprint': format_fingerprint(fingerprint),
            },
        ],
    }
    os.makedirs(arguments.output, exist_ok=True)
    with open(os.path.join(arguments.output, 'update.json'), 'w', encoding='utf-8', newline='\n') as file:
        json.dump(data, file, ensure_ascii=False, indent=1)
        file.write('\n')
    print('update.json: %s (%d), %d bytes, %s' % (version_name, version_code, data['client'][0]['length'],
                                                   data['client'][0]['fingerprint']))

    names = [name.strip() for name in arguments.extensions.split(',') if name.strip()]
    if names:
        try:
            uri, extensions = read_extensions(arguments.extensions_uri)
        except Exception as e:
            warn('List of extensions can\'t be read, their packages are not copied: %s' % e)
            names = []
        for name in names:
            copy_extension(name, uri, extensions, tools, arguments.output)


if __name__ == '__main__':
    main()
