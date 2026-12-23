#!/usr/bin/env python3
#
# Check the English texts that a change adds or edits
#
# The source texts are written in British English, see british_english.txt.
# This script compares the translatable texts of the C code, the Vue UI and
# the help pages in the working tree with those in the git commit BASE. It
# prints a GitHub Actions warning for each new text with an American
# spelling, and a notice for each edited text, because an edit can drop the
# existing translations of that text on Transifex.
#
# The result is only advice, so the exit code is 0 when something is found.
# Needs Python 3, git and xgettext.
#

import ast
import difflib
import os
import re
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
VUE_XGETTEXT = os.path.join(ROOT, 'support', 'vue_xgettext.py')
WORDS = os.path.join(ROOT, 'support', 'british_english.txt')

VUE_DIR = 'src/webui/static-vue/src/'
VUE_SKIP = re.compile(r'\.test\.ts$|/__tests__/|/__helpers__/|/views/_dev/')

# code, link targets, HTML tags and URLs are not English text
NOT_TEXT = re.compile(r'`[^`]*`|\]\([^)]*\)|<[^>]*>|https?://\S+')

# an edited text is at least this similar to the text it replaces
SIMILAR = 0.8


def git(*args):
  return subprocess.run(('git', '-C', ROOT) + args, check=True,
                        stdout=subprocess.PIPE).stdout


def kind(fn):
  if fn.startswith('src/') and fn.endswith('.c'):
    return 'c'
  if fn.startswith(VUE_DIR) and fn.endswith(('.ts', '.vue')) and \
     not VUE_SKIP.search(fn):
    return 'vue'
  if fn.startswith('docs/') and fn.endswith('.md'):
    return 'docs'
  return None


def read_po(po):
  """Returns {text: (file, line)} for the texts of a template"""
  texts = {}
  for entry in po.split('\n\n'):
    ref = re.search(r'^#: (\S+):(\d+)', entry, re.M)
    if not ref:
      continue
    for m in re.finditer(r'^msgid(?:_plural)? ((?:".*"\n?)+)', entry, re.M):
      text = ''.join(ast.literal_eval(s) for s in m.group(1).splitlines())
      texts.setdefault(text, (ref.group(1), int(ref.group(2))))
  return texts


def xgettext(top, files, *args):
  if not files:
    return {}
  cmd = ['xgettext', '--from-code=utf-8', '--no-wrap', '-k_', '-kN_',
         '-o', '-', '-D', top] + list(args) + files
  po = subprocess.run(cmd, check=True, stdout=subprocess.PIPE).stdout
  return read_po(po.decode('utf-8'))


def read_docs(top, files):
  texts = {}
  for fn in files:
    with open(os.path.join(top, fn), encoding='utf-8') as f:
      for n, line in enumerate(f, 1):
        if line.strip():
          texts.setdefault(line.strip(), (fn, n))
  return texts


def read_texts(top, files):
  files = [fn for fn in files if os.path.isfile(os.path.join(top, fn))]
  texts = xgettext(top, [fn for fn in files if kind(fn) == 'c'],
                   '--language=C')
  vue = [fn for fn in files if kind(fn) == 'vue']
  if vue:
    with tempfile.TemporaryDirectory() as tmp:
      subprocess.run([sys.executable, VUE_XGETTEXT, '--out=' + tmp] + vue,
                     check=True, cwd=top)
      texts.update(xgettext(tmp, vue, '--language=JavaScript', '-k_n:1,2'))
  texts.update(read_docs(top, [fn for fn in files if kind(fn) == 'docs']))
  return texts


def read_words():
  words = []
  with open(WORDS, encoding='utf-8') as f:
    for line in f:
      if not line.strip() or line.startswith('#'):
        continue
      american, british, note = (line.strip().split(None, 2) + [''])[:3]
      pattern = re.escape(american).replace(r'\*', r'([a-z]*)')
      words.append((re.compile(r'\b' + pattern + r'\b', re.I),
                    british.replace('*', ''), note))
  return words


def find_american(text, words):
  """Returns [(word, British spelling, note)] for the text"""
  text = NOT_TEXT.sub(' ', text)
  found = []
  for pattern, british, note in words:
    for m in pattern.finditer(text):
      new = british + ''.join(m.groups()).lower()
      if m.group(0)[0].isupper():
        new = new[0].upper() + new[1:]
      if (m.group(0), new, note) not in found:
        found.append((m.group(0), new, note))
  return found


def annotate(level, title, where, msg):
  msg = msg.replace('%', '%25').replace('\r', '%0D').replace('\n', '%0A')
  print('::%s file=%s,line=%d,title=%s::%s' % (level, where[0], where[1],
                                               title, msg))


def main(argv):
  if len(argv) != 1:
    sys.exit('usage: check_english.py BASE')
  base = argv[0]
  names = git('diff', '--name-only', '--no-renames', '-z', base)
  files = [fn for fn in names.decode('utf-8').split('\0') if kind(fn)]
  with tempfile.TemporaryDirectory() as tmp:
    in_base = git('ls-tree', '-r', '-z', '--name-only', base)
    in_base = set(in_base.decode('utf-8').split('\0'))
    for fn in files:
      if fn in in_base:
        path = os.path.join(tmp, fn)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as f:
          f.write(git('show', base + ':' + fn))
    old = read_texts(tmp, files)
  new = read_texts(ROOT, files)
  removed = [text for text in old if text not in new]
  added = [text for text in new if text not in old]

  words = read_words()
  summary = []
  for text in added:
    where = new[text]
    for word, british, note in find_american(text, words):
      msg = '"%s" is American English, use "%s"' % (word, british)
      if note:
        msg += ' ' + note
      annotate('warning', 'American spelling', where, msg)
      summary.append('* `%s:%d`: %s' % (where + (msg,)))
  for text in added:
    where = new[text]
    if difflib.get_close_matches(text, removed, 1, SIMILAR):
      msg = 'This edits an existing text, which can drop its translations'
      annotate('notice', 'Edited text', where, msg)
      summary.append('* `%s:%d`: %s' % (where + (msg,)))
  if not summary:
    print('No American spellings or edited texts found')
  elif os.environ.get('GITHUB_STEP_SUMMARY'):
    with open(os.environ['GITHUB_STEP_SUMMARY'], 'a', encoding='utf-8') as f:
      f.write('\n'.join(summary) + '\n')


if __name__ == '__main__':
  main(sys.argv[1:])
