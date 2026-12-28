#!/usr/bin/env python3
"""Bring a newer PS2Recomp into our changed copy, external/PS2Recomp (issue 073).

Our repository has no link to upstream: no remote, no submodule, no subtree, none of its commits. DW5XL_VENDORED.md names
the upstream version our copy is at ("- Upstream version: `<commit>`"). `merge` takes that version, a newer one and our
folder, lets git merge the three as plain folders and writes the result into the working tree. It never commits.

  git clone https://github.com/ran-j/PS2Recomp.git <somewhere outside this repository>
  tools/merge_ps2recomp.py merge --upstream <that clone> --to <commit>
  ... solve the conflicts: our changes are kept or adapted, not just overridden ...
  tools/merge_ps2recomp.py lost --upstream <that clone>                  # before the commit
  tools/merge_ps2recomp.py lost --upstream <that clone> --before HEAD~1  # after it

`lost` lists what the result no longer has of our changes: lines and files we had added, and lines we had taken out that
are back. Each needs a reason. It compares lines, not meaning: a changed line shows up although its content was adapted.

Exit codes: 0 done, 1 conflicts to solve / something is missing, 2 not possible.
"""
import argparse
import collections
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

COPY = 'external/PS2Recomp'
RECORD = 'DW5XL_VENDORED.md'
VERSION = re.compile(r'^(- Upstream version: `)([0-9a-f]{40})(`)(.*)$', re.M)


class NotPossible(Exception):
    pass


class Git:
    """Git in our repository that also sees upstream's objects. What it makes goes to a folder that is thrown away."""

    def __init__(self, repo, upstream, scratch):
        self.repo = repo
        self.env = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
        ours, theirs = self.objects(repo), self.objects(upstream)
        Path(scratch, 'objects').mkdir()
        self.env.update(GIT_OBJECT_DIRECTORY=str(Path(scratch, 'objects')),
                        GIT_ALTERNATE_OBJECT_DIRECTORIES=os.pathsep.join([ours, theirs]))

    def objects(self, repo):
        done = subprocess.run(['git', 'rev-parse', '--path-format=absolute', '--git-path', 'objects'], cwd=repo,
                              env=self.env, capture_output=True, text=True)
        if done.returncode:
            raise NotPossible(f'{repo} is not a git repository')
        return done.stdout.strip()

    def __call__(self, *args, ok=(0,)):
        done = subprocess.run(['git', *args], cwd=self.repo, env=self.env, capture_output=True)
        if done.returncode not in ok:
            raise NotPossible(f'git {args[0]}: ' + done.stderr.decode('utf-8', 'replace').strip())
        return done.stdout

    def text(self, *args):
        return self(*args).decode('utf-8', 'replace').strip()

    def tree(self, what):
        return self.text('rev-parse', '--verify', what)

    def upstream_tree(self, commit):
        tree = self.tree(commit + '^{tree}')
        if any(line.startswith('?') for line in self.text('rev-list', '--objects', '--missing=print', tree).splitlines()):
            raise NotPossible(f'the upstream clone does not hold every file of {commit[:7]}: use a full clone')
        return tree

    def files(self, tree):
        entries = (entry.split('\t', 1) for entry in self('ls-tree', '-r', '-z', tree).decode('utf-8').split('\0') if entry)
        return {name: head.split()[2] for head, name in entries}

    def texts(self, blobs):
        """The lines of many files with one git process: started once per file it takes minutes on Windows."""
        wanted = sorted(set(blobs) - {None})
        done = subprocess.run(['git', 'cat-file', '--batch'], cwd=self.repo, env=self.env, capture_output=True,
                              input=''.join(blob + '\n' for blob in wanted).encode())
        texts, at = {None: []}, 0
        for blob in wanted:
            end = done.stdout.index(b'\n', at)
            head = done.stdout[at:end].split()
            if len(head) != 3 or head[0].decode() != blob:
                raise NotPossible(f'git cannot read {blob}')
            start = end + 1
            at = start + int(head[2]) + 1
            texts[blob] = done.stdout[start:at - 1].decode('utf-8', 'replace').splitlines()
        return texts


def version_in(text):
    found = VERSION.search(text)
    if not found:
        raise NotPossible(f'{COPY}/{RECORD} has no line "- Upstream version: `<commit>`"')
    return found[2]


def merge(git, folder, to):
    if git.text('status', '--porcelain', '--', COPY):
        raise NotPossible(f'{COPY} has changes that are not committed')
    record = folder / RECORD
    old, new = version_in(record.read_text(encoding='utf-8')), git.text('rev-parse', '--verify', to + '^{commit}')
    if old == new:
        print(f'our copy is at {new[:7]} already: nothing to merge')
        return 0
    base, ours, theirs = git.upstream_tree(old), git.tree(f'HEAD:{COPY}'), git.upstream_tree(new)
    out = git('merge-tree', '--write-tree', '-z', '--name-only', f'--merge-base={base}', ours, theirs, ok=(0, 1)).decode('utf-8')
    parts = out.split('\0\0', 1)[0].split('\0')
    result, conflicted = parts[0], sorted(name for name in parts[1:] if name)

    markers = {}
    for change in zip(*[iter(git('diff-tree', '-r', '-z', '--raw', '--no-renames', ours, result).decode('utf-8').split('\0'))] * 2):
        blob, name = change[0].split()[3], change[1]
        path = folder / name
        if not blob.strip('0'):
            path.unlink()
            continue
        data = git('cat-file', 'blob', blob)
        if name in conflicted:
            data = data.replace(b'<<<<<<< ' + ours.encode(), b'<<<<<<< ours')
            data = data.replace(b'>>>>>>> ' + theirs.encode(), b'>>>>>>> upstream ' + new[:7].encode())
            markers[name] = len(re.findall(rb'^<<<<<<< ours\r?$', data, re.M))
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    text = record.read_bytes().decode('utf-8')
    date = git.text('log', '-1', '--format=%cs', new)
    record.write_bytes(VERSION.sub(rf'\g<1>{new}\g<3> ({date}).', text, count=1).encode('utf-8'))

    was, mine, his = git.files(base), git.files(ours), git.files(theirs)
    both = [name for name in sorted(set(mine) | set(his)) if mine.get(name) != was.get(name) and his.get(name) != was.get(name)]
    quiet = [name for name in both if name not in conflicted and mine.get(name) != his.get(name)]
    count = sum(markers.get(name) or 1 for name in conflicted)
    print(f'upstream {old[:7]} -> {new[:7]}: {sum(his.get(n) != was.get(n) for n in set(was) | set(his))} files changed there')
    print(f'{count} conflict{"" if count == 1 else "s"} in {len(conflicted)} files' + (':' if conflicted else ''))
    for name in conflicted:
        print(f'  {markers.get(name) or "whole file"}  {name}')
    print(f'{len(quiet)} files changed on both sides and merged without a conflict' + (', to be read:' if quiet else ''))
    for name in quiet:
        print(f'  {name}')
    return 1 if conflicted else 0


def telling(line):
    return len(re.findall(r'\w', line)) >= 3


def lost(git, folder, before):
    record = git('cat-file', 'blob', f'{before}:{COPY}/{RECORD}').decode('utf-8')
    base = git.upstream_tree(version_in(record))
    theirs = git.upstream_tree(version_in((folder / RECORD).read_text(encoding='utf-8')))
    was, mine, his = git.files(base), git.files(git.tree(f'{before}:{COPY}')), git.files(theirs)
    findings = 0
    changed = [name for name in sorted(set(mine) | set(was)) if name != RECORD and mine.get(name) != was.get(name)]
    texts = git.texts(tree.get(name) for tree in (was, mine, his) for name in changed)
    for name in changed:
        path, report = folder / name, []
        if name in mine and not path.exists():
            report.append('the file is gone')
        elif path.exists():
            text = path.read_bytes().decode('utf-8', 'replace').splitlines()
            if name not in mine and name not in his:
                report.append('we had removed this file, it is back')
            if any(line.startswith('<<<<<<< ours') for line in text):
                report.append('open conflict')
            b, o, t, r = (collections.Counter(filter(telling, (line.strip() for line in lines))) for lines in (
                texts[was.get(name)], texts[mine.get(name)], texts[his.get(name)], text))
            for line in dict.fromkeys([*o, *b]):
                our, their = o[line] - b[line], t[line] - b[line]
                # As often as in our copy, less what upstream took out; no more than there, but for what upstream added.
                if our > 0 and r[line] < o[line] + min(0, their):
                    report.append(f'ours, missing: {line}')
                elif our < 0 and r[line] > o[line] + max(0, their):
                    report.append(f'taken out by us, back: {line}')
        if report:
            findings += len(report)
            print(name)
            for entry in report:
                print(f'  {entry}')
    print(f'{findings} findings' if findings else 'nothing of ours is missing')
    return 1 if findings else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--repo', type=Path, default=Path(__file__).resolve().parents[1], help=argparse.SUPPRESS)
    commands = parser.add_subparsers(dest='command', required=True)
    one = commands.add_parser('merge', help='merge a newer upstream version into the working tree')
    one.add_argument('--to', required=True, help='the upstream commit to bring in')
    two = commands.add_parser('lost', help='list what is missing of our changes')
    two.add_argument('--before', default='HEAD', help='our commit before the merge (default: HEAD, for a merge not committed yet)')
    for command in (one, two):
        command.add_argument('--upstream', type=Path, required=True, help='a full clone of PS2Recomp outside this repository')
    args = parser.parse_args()
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    with tempfile.TemporaryDirectory(prefix='merge-ps2recomp-', ignore_cleanup_errors=True) as scratch:
        try:
            git, folder = Git(args.repo, args.upstream, scratch), args.repo / COPY
            return merge(git, folder, args.to) if args.command == 'merge' else lost(git, folder, args.before)
        except NotPossible as reason:
            print(f'not possible: {reason}', file=sys.stderr)
            return 2


if __name__ == '__main__':
    sys.exit(main())
