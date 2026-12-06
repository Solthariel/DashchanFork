#!/usr/bin/env python3
"""Prints notes of the GitHub release for the versionCode from build.gradle.

The notes have the style of the release 3.1.4-experimental-1.7: the previous version, "Что нового"
from metadata/ru/changelogs/<code>.txt, installation and acknowledgements.
"""

import json
import re
import sys


def main():
    with open('build.gradle', encoding='utf-8') as file:
        code = int(re.search(r'versionCode (\d+)', file.read()).group(1))
    with open('metadata/versions.json', encoding='utf-8') as file:
        versions = json.load(file)['versions']
    index = next(i for i, version in enumerate(versions) if version['code'] == code)
    previous = versions[index - 1]['name'] if index > 0 else None
    with open('metadata/ru/changelogs/%d.txt' % code, encoding='utf-8') as file:
        changes = [re.sub(r'^\* ', '- ', line.rstrip()) for line in file if line.strip()]

    lines = []
    if previous:
        lines.append('Форк [DashchanFork](https://github.com/TrixiEther/DashchanFork) от TrixiEther, '
                     'следующая версия после %s.' % previous)
        lines.append('')
    lines += ['## Что нового', ''] + changes + [
        '',
        '## Установка',
        '',
        'Скачай `DashchanFork-release.apk` ниже. APK подписан ключом этого форка, поэтому поверх сборок '
        'TrixiEther он не ставится: старое приложение нужно удалить. Встроенному видеоплееру нужен '
        'Android 5.0 или новее.',
        '',
        '## Благодарности',
        '',
        '- Mishiranu: автор Dashchan и расширений',
        '- TrixiEther: автор DashchanFork, основы этого форка, и актуальных расширений',
        '- DeliriumCuriosity: исправление воспроизведения HE-AACv2 в 1.6.6',
    ]
    sys.stdout.write('\n'.join(lines) + '\n')


if __name__ == '__main__':
    main()
