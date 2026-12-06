// Labels a bug report by the Category chosen in ISSUE_TEMPLATE/bug_report.yml.

const AREAS = {
  'WebGUI': 'WEBGUI',
  'DVB': 'DVB',
  'Muxes': 'DVB',
  'Demultiplexing': 'DVB',
  'SAT>IP': 'DVB',
  'HDHomeRun': 'DVB',
  'IPTV': 'IPTV',
  'EPG': 'EPG',
  'PVR/DVR': 'DVR',
  'Timeshifting': 'DVR',
  'Transcoding': 'TRANSCODING',
  'HTSP': 'STREAMING',
  'Streaming': 'STREAMING',
  'Descrambling': 'DESCRAMBLING',
  'Packaging': 'BUILDSYSTEM',
};

// GitHub renders each form field as "### <label>", a blank line and the
// value. The first heading wins, so text pasted into a field cannot
// override a field above it.
function formField(body, name) {
  const sections = String(body || '').split(/^###[ \t]+/m).slice(1);
  for (const section of sections) {
    const newline = section.indexOf('\n');
    const heading = newline < 0 ? section : section.slice(0, newline);
    if (heading.trim() === name) {
      const value = newline < 0 ? '' : section.slice(newline + 1).trim();
      return value === '_No response_' ? '' : value;
    }
  }
  return null;
}

function areaLabel(body) {
  const version = formField(body, 'Tvheadend Version');
  // Not the bug form, or a version that enforce-issue-template.yml closes
  if (!version || /unsupported/i.test(version)) {
    return null;
  }
  return AREAS[formField(body, 'Category')] || null;
}

async function run({ github, context, core }) {
  const issueRef = { ...context.repo, issue_number: context.payload.issue.number };
  // The event can be older than the last edit, so read the issue again
  const { data: issue } = await github.rest.issues.get(issueRef);
  if (issue.state !== 'open') {
    return;
  }

  const label = areaLabel(issue.body);
  if (!label) {
    return;
  }

  const current = issue.labels.map((l) => l.name.toUpperCase());
  if (Object.values(AREAS).some((area) => current.includes(area))) {
    return;
  }

  // Only use labels that the maintainers have created
  try {
    await github.rest.issues.getLabel({ ...context.repo, name: label });
  } catch (error) {
    if (error.status !== 404) {
      throw error;
    }
    core.warning(`The ${label} label does not exist, not adding it`);
    return;
  }
  await github.rest.issues.addLabels({ ...issueRef, labels: [label] });
}

module.exports = { AREAS, areaLabel, run };
