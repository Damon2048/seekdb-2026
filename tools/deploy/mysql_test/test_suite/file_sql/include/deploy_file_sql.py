#!/usr/bin/env python3
"""Deploy disposable file SQL fixtures; never removes an unmarked directory."""
import argparse
from pathlib import Path
import shutil


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--target', required=True, type=Path)
    parser.add_argument('--source', type=Path)
    parser.add_argument('--cleanup', action='store_true')
    parser.add_argument('--mutate', action='store_true')
    parser.add_argument('--assert-clean', action='store_true')
    args = parser.parse_args()
    target = args.target.absolute()
    marker = target / '.seekdb-file-sql-fixture'
    if target.exists():
        if not marker.is_file() or marker.read_text() != str(target):
            raise SystemExit('refusing to alter an unmarked fixture directory')
    elif args.cleanup or args.mutate or args.assert_clean:
        raise SystemExit('fixture directory does not exist')
    if args.cleanup:
        shutil.rmtree(target)
    elif args.mutate:
        path = target / 'input/change.csv'
        with path.open('a', encoding='utf8') as stream:
            stream.write('5,new,1,true,2024-03-04,2024-03-04 00:00:00,\n')
    elif args.assert_clean:
        if (target / 'input/failed.csv').exists() or list((target / 'input').glob('.seekdb-copy-*')):
            raise SystemExit('COPY failure leaked output or a temporary file')
    else:
        if args.source is None or not args.source.is_dir():
            raise SystemExit('source fixture directory is required')
        if target.exists():
            shutil.rmtree(target)
        target.mkdir(parents=True)
        marker.write_text(str(target))
        shutil.copytree(args.source, target / 'input')
        shutil.copy2(target / 'input/people.csv', target / 'input/change.csv')
        (target / 'outside.csv').write_text('secret\noutside-boundary\n')
        (target / 'input/escape.csv').symlink_to('../outside.csv')
        (target / 'input/escape_dir').symlink_to('..', target_is_directory=True)
        (target / 'input-neighbor').mkdir()
        (target / 'input-neighbor/secret.csv').write_text('secret\nneighbor\n')


if __name__ == '__main__':
    main()
