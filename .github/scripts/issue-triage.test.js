// node --test .github/scripts/issue-triage.test.js

const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const test = require('node:test');
const { AREAS, areaLabel, run } = require('./issue-triage.js');

// Categories that do not point at one part of the server
const NO_AREA = ['Not sure', 'API', 'Configuration', 'General', 'Parsers',
  'Service Mapping', 'Other..'];

function bugReport({ version = 'v4.3 (stable)', category = 'IPTV',
                     description = '' } = {}) {
  return `### Tvheadend Version\n\n${version}\n\n### Category\n\n${category}\n\n` +
    `### Description\n\n${description}`;
}

function fakeGitHub({ state = 'open', labels = [], existing = ['IPTV'] } = {}) {
  const added = [];
  const issues = {
    get: async () => ({
      data: { state, body: bugReport(), labels: labels.map((name) => ({ name })) },
    }),
    getLabel: async ({ name }) => {
      if (!existing.includes(name)) {
        throw Object.assign(new Error('Not Found'), { status: 404 });
      }
    },
    addLabels: async ({ labels: names }) => added.push(...names),
  };
  const context = { repo: { owner: 'o', repo: 'r' }, payload: { issue: { number: 1 } } };
  return { github: { rest: { issues } }, context, core: { warning: () => {} }, added };
}

test('every category in the form is mapped or left out on purpose', () => {
  const form = fs.readFileSync(
    path.join(__dirname, '../ISSUE_TEMPLATE/bug_report.yml'), 'utf8');
  const block = form.split('id: category')[1].split('multiple:')[0];
  const options = [...block.matchAll(/^\s+- (.+)$/gm)].map((m) => m[1].trim());
  assert.deepEqual(options.filter((o) => !(o in AREAS)).sort(), [...NO_AREA].sort());
  assert.deepEqual(Object.keys(AREAS).filter((c) => !options.includes(c)), []);
});

test('maps a category to its area', () => {
  assert.equal(areaLabel(bugReport()), 'IPTV');
  assert.equal(areaLabel(bugReport({ category: 'SAT>IP' })), 'DVB');
  assert.equal(areaLabel(bugReport({ category: 'Not sure' })), null);
});

test('ignores other issues and unsupported versions', () => {
  assert.equal(areaLabel('Proposal: no form here'), null);
  assert.equal(areaLabel(bugReport({ version: 'v4.2 (unsupported)' })), null);
  assert.equal(areaLabel(bugReport({ version: '_No response_' })), null);
});

test('a heading pasted into the description does not change the category', () => {
  const body = bugReport({ description: 'From the log:\n### Category\n\nEPG' });
  assert.equal(areaLabel(body), 'IPTV');
});

test('labels an open report that has no area yet', async () => {
  const gh = fakeGitHub();
  await run(gh);
  assert.deepEqual(gh.added, ['IPTV']);
});

test('keeps an area label that is already set', async () => {
  const gh = fakeGitHub({ labels: ['DVR'] });
  await run(gh);
  assert.deepEqual(gh.added, []);
});

test('leaves closed issues alone', async () => {
  const gh = fakeGitHub({ state: 'closed' });
  await run(gh);
  assert.deepEqual(gh.added, []);
});

test('does not add a label that does not exist', async () => {
  const gh = fakeGitHub({ existing: [] });
  await run(gh);
  assert.deepEqual(gh.added, []);
});
