"""073: merging a newer PS2Recomp into our copy, without a link to upstream and without losing our changes."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / 'tools' / 'merge_ps2recomp.py'
COPY = 'external/PS2Recomp'
RECORD = COPY + '/DW5XL_VENDORED.md'
LINES = [f'line {n} of the file' for n in range(1, 21)]


class MergePS2Recomp(unittest.TestCase):
    def setUp(self):
        scratch = tempfile.TemporaryDirectory(prefix='merge-ps2recomp-', ignore_cleanup_errors=True)
        self.addCleanup(scratch.cleanup)
        self.up, self.port = Path(scratch.name, 'upstream'), Path(scratch.name, 'port')
        for repo in (self.up, self.port):
            repo.mkdir()
            self.git(repo, 'init', '-q')
        self.write(self.up, 'a.cpp', LINES)
        self.write(self.up, 'b.cpp', LINES)
        self.write(self.up, 'old.cpp', ['int unused_old_file();'])
        self.base = self.commit(self.up, 'base')
        for name in ('a.cpp', 'b.cpp', 'old.cpp'):
            self.write(self.port, f'{COPY}/{name}', (self.up / name).read_text().splitlines())
        self.write(self.port, RECORD, ['# Our copy', f'- Upstream version: `{self.base}` (made up)', 'More text.'])
        self.write(self.port, 'app.cpp', ['int the_port();'])
        self.commit(self.port, 'copy')

    def git(self, repo, *args, check=True):
        env = {k: v for k, v in os.environ.items() if not k.startswith('GIT_')}
        env.update(GIT_CONFIG_GLOBAL=os.devnull, GIT_CONFIG_NOSYSTEM='1')
        for who in ('AUTHOR', 'COMMITTER'):
            env.update({f'GIT_{who}_NAME': 'Test', f'GIT_{who}_EMAIL': 'test@example.invalid'})
        done = subprocess.run(['git', '-c', 'core.autocrlf=false', *args], cwd=repo, env=env, capture_output=True, text=True)
        if check:
            self.assertEqual(done.returncode, 0, done.stderr)
        return done.stdout.strip() if check else done

    def write(self, repo, name, lines):
        path = repo / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(('\n'.join(lines) + '\n').encode())

    def lines(self, name):
        return (self.port / COPY / name).read_text().splitlines()

    def commit(self, repo, message):
        self.git(repo, 'add', '-A')
        self.git(repo, 'commit', '-q', '-m', message)
        return self.git(repo, 'rev-parse', 'HEAD')

    def run_script(self, *args):
        return subprocess.run([sys.executable, str(SCRIPT), '--repo', str(self.port), *args], capture_output=True, text=True)

    def merge(self, to):
        return self.run_script('merge', '--upstream', str(self.up), '--to', to)

    def edited(self, number, text):
        return [text if n == number else line for n, line in enumerate(LINES, 1)]

    def test_both_sides_are_kept_and_the_version_is_recorded(self):
        self.write(self.port, f'{COPY}/a.cpp', self.edited(2, 'our change here'))
        self.write(self.port, f'{COPY}/ours.cpp', ['int our_own_file();'])
        self.commit(self.port, 'ours')
        self.write(self.up, 'a.cpp', self.edited(18, 'their change here'))
        self.write(self.up, 'new.cpp', ['int their_new_file();'])
        (self.up / 'old.cpp').unlink()
        new = self.commit(self.up, 'theirs')

        done = self.merge(new)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        self.assertEqual((self.lines('a.cpp')[1], self.lines('a.cpp')[17]), ('our change here', 'their change here'))
        self.assertEqual(self.lines('new.cpp'), ['int their_new_file();'])
        self.assertEqual(self.lines('ours.cpp'), ['int our_own_file();'])
        self.assertFalse((self.port / COPY / 'old.cpp').exists())
        self.assertIn(f'- Upstream version: `{new}`', (self.port / RECORD).read_text())
        self.assertIn('More text.', (self.port / RECORD).read_text())
        self.assertIn('a.cpp', done.stdout)  # changed on both sides without a conflict: named, so that it gets read

        self.commit(self.port, 'merged')
        again = self.merge(new)
        self.assertEqual(again.returncode, 0, again.stdout + again.stderr)
        self.assertIn('nothing to merge', again.stdout)
        self.assertEqual(self.git(self.port, 'status', '--porcelain'), '')

    def test_no_link_to_upstream_is_left(self):
        self.write(self.up, 'a.cpp', self.edited(18, 'their change here'))
        new = self.commit(self.up, 'theirs')
        before = self.git(self.port, 'rev-parse', 'HEAD')
        self.assertEqual(self.merge(new).returncode, 0)
        self.assertEqual(self.git(self.port, 'rev-parse', 'HEAD'), before)  # it never commits
        self.commit(self.port, 'merged')
        for commit in (self.base, new):
            self.assertNotEqual(self.git(self.port, 'cat-file', '-e', commit, check=False).returncode, 0)
        self.assertEqual(self.git(self.port, 'remote'), '')
        self.assertFalse((self.port / '.git/objects/info/alternates').exists())
        self.assertEqual(self.git(self.port, 'rev-list', '--count', '--min-parents=2', 'HEAD'), '0')

    def test_a_conflict_shows_both_sides(self):
        self.write(self.port, f'{COPY}/a.cpp', self.edited(5, 'our version of it'))
        self.commit(self.port, 'ours')
        self.write(self.up, 'a.cpp', self.edited(5, 'their version of it'))
        new = self.commit(self.up, 'theirs')
        done = self.merge(new)
        self.assertEqual(done.returncode, 1, done.stdout + done.stderr)
        text = self.lines('a.cpp')
        for wanted in ('<<<<<<< ours', 'our version of it', 'their version of it', f'>>>>>>> upstream {new[:7]}'):
            self.assertIn(wanted, text)
        self.assertIn('1 conflict', done.stdout)
        self.assertEqual(self.lines('b.cpp'), LINES)

    def test_lost_names_every_line_of_ours_that_went_missing(self):
        ours = self.edited(5, 'our version of it')
        ours.remove(LINES[9])                    # ours took line 10 out
        self.write(self.port, f'{COPY}/a.cpp', ours)
        self.commit(self.port, 'ours')
        self.write(self.up, 'a.cpp', self.edited(5, 'their version of it'))
        self.assertEqual(self.merge(self.commit(self.up, 'theirs')).returncode, 1)

        self.write(self.port, f'{COPY}/a.cpp', ours)
        kept = self.run_script('lost', '--upstream', str(self.up))
        self.assertEqual(kept.returncode, 0, kept.stdout + kept.stderr)

        self.write(self.port, f'{COPY}/a.cpp', self.edited(5, 'their version of it'))  # everything overridden
        lost = self.run_script('lost', '--upstream', str(self.up))
        self.assertEqual(lost.returncode, 1, lost.stdout + lost.stderr)
        self.assertIn('our version of it', lost.stdout)
        self.assertIn(LINES[9], lost.stdout)     # and what we had taken out is back

        self.commit(self.port, 'merged')         # the same question after the commit
        self.assertEqual(self.run_script('lost', '--upstream', str(self.up), '--before', 'HEAD~1').returncode, 1)

    def test_lost_counts_what_we_had_not_what_upstream_adds(self):
        ours = LINES[:4] + ['both sides add this'] + LINES[4:]
        self.write(self.port, f'{COPY}/a.cpp', ours)
        self.commit(self.port, 'ours')
        self.write(self.up, 'a.cpp', LINES[:4] + ['both sides add this', 'their own', 'both sides add this'] + LINES[4:])
        self.merge(self.commit(self.up, 'theirs'))
        self.write(self.port, f'{COPY}/a.cpp', ours)
        kept = self.run_script('lost', '--upstream', str(self.up))
        self.assertEqual(kept.returncode, 0, kept.stdout + kept.stderr)

    def test_lost_names_a_file_of_ours_that_went_missing_and_open_conflicts(self):
        self.write(self.port, f'{COPY}/ours.cpp', ['int our_own_file();'])
        self.write(self.port, f'{COPY}/a.cpp', self.edited(5, 'our version of it'))
        self.commit(self.port, 'ours')
        self.write(self.up, 'a.cpp', self.edited(5, 'their version of it'))
        self.merge(self.commit(self.up, 'theirs'))
        (self.port / COPY / 'ours.cpp').unlink()
        lost = self.run_script('lost', '--upstream', str(self.up))
        self.assertEqual(lost.returncode, 1)
        self.assertIn('ours.cpp', lost.stdout)
        self.assertIn('open conflict', lost.stdout)

    def test_uncommitted_changes_are_refused(self):
        self.write(self.up, 'a.cpp', self.edited(18, 'their change here'))
        new = self.commit(self.up, 'theirs')
        self.write(self.port, f'{COPY}/b.cpp', self.edited(3, 'not committed yet'))
        done = self.merge(new)
        self.assertEqual(done.returncode, 2)
        self.assertEqual(self.lines('b.cpp')[2], 'not committed yet')
        self.assertEqual(self.lines('a.cpp'), LINES)

    def test_a_missing_version_is_refused(self):
        self.write(self.port, RECORD, ['# Our copy', 'no version named'])
        self.commit(self.port, 'record lost')
        done = self.merge(self.base)
        self.assertEqual(done.returncode, 2)
        self.assertIn('Upstream version', done.stderr)


if __name__ == '__main__':
    unittest.main()
