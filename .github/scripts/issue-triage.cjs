// SPDX-License-Identifier: GPL-3.0-or-later
// Issue triage for .github/workflows/issues.yml. discoverTriage picks the issues, prepareTriage
// writes the snapshot the model reads (in a job whose token can only read), and publishTriage
// checks the model's answer against the live issue and is the only part that writes: one
// comment, one triage:* label, and closing or reopening when the policy allows. A report
// without logs never reaches the model: handleLogs closes it, and its author's reply with
// them brings it back to triage. handleStale closes what waits too long for its author, and a
// release (RELEASE_TAG) sends the reports it may have fixed through triage once more.
const { createHash } = require('node:crypto');
const fs = require('node:fs');
const path = require('node:path');

const SIGNATURE = '*iDroid Bot*';
const VERSION = 1;
const MARKER = 'idroid-issue-triage';
const DEFAULT_MAX_TRIAGES = 10;
const DEFAULT_SWEEP_HOURS = 6;
const DEFAULT_MAX_RELEASE_TRIAGES = 30;
const RELEASE_CLOSES = ['fixed', 'duplicate'];
// How long a report labelled triage:needs-info waits for its author before it is closed.
const DEFAULT_STALE_DAYS = 7;
// A thread the bot has answered this often needs a person, not another round.
const MAX_ROUNDS = 3;
const MAX_COMMENT = 4000;
const MAX_BODY = 20000;
const MAX_COMMENT_CONTEXT = 8000;
const MAX_ATTACHMENTS = 5;
const PROJECT = ['OWNER', 'MEMBER', 'COLLABORATOR'];
const TRACKING = 'other issues were closed as duplicates of it';
const LANGUAGES = ['en', 'zh'];
const CONFIDENCES = ['high', 'medium', 'low'];
const CATEGORIES = [
    'bug', 'needs_info', 'duplicate', 'fixed', 'fixed_on_main', 'unsupported', 'feature_request', 'question', 'invalid',
];
// The categories the bot may close, and how. Closing also needs a high confidence, and the
// category in ISSUE_TRIAGE_CLOSE when that is set.
const CLOSE_REASONS = {
    duplicate: 'DUPLICATE', fixed: 'COMPLETED', invalid: 'NOT_PLANNED',
    unsupported: 'NOT_PLANNED', feature_request: 'NOT_PLANNED', question: 'NOT_PLANNED',
};
// Exactly one of these labels marks the latest triage of an issue.
const TRIAGE_LABELS = {
    bug: { name: 'triage:bug', color: 'd73a4a', description: 'iDroid Bot: a bug report with enough to act on' },
    needs_info: { name: 'triage:needs-info', color: 'fbca04', description: 'iDroid Bot: waiting for logs or details from the reporter' },
    duplicate: { name: 'triage:duplicate', color: 'cfd3d7', description: 'iDroid Bot: the same problem as another issue' },
    fixed: { name: 'triage:fixed', color: '0e8a16', description: 'iDroid Bot: fixed in a release newer than the report' },
    fixed_on_main: { name: 'triage:fixed-on-main', color: 'c2e0c6', description: 'iDroid Bot: fixed on main, waiting for a release' },
    unsupported: { name: 'triage:unsupported', color: 'e4e669', description: 'iDroid Bot: the device is below what iDroid needs' },
    feature_request: { name: 'triage:feature', color: 'a2eeef', description: 'iDroid Bot: an idea or a request, for Discussions' },
    question: { name: 'triage:question', color: 'd876e3', description: 'iDroid Bot: a question, for Discussions' },
    invalid: { name: 'triage:invalid', color: 'e4e669', description: 'iDroid Bot: nothing to act on' },
    error: { name: 'triage:error', color: 'b60205', description: 'iDroid Bot: triage run failed; re-run the workflow' },
};
const TRIAGE_LABEL_NAMES = Object.values(TRIAGE_LABELS).map(label => label.name);
const LOGS_LABEL = { name: 'needs-logs', color: 'FBCA04', description: 'A bug report waiting for its logs' };
// What counts as logs given: a link to an uploaded file or a gist, in the issue or in a comment
// of its author's. A ZIP's name alone is not: it is what is left when the upload failed.
const LOGS = /(github\.com\/user-attachments\/files\/|github\.com\/[^/ ]+\/[^/ ]+\/files\/|gist\.github\.com\/)/i;
const ATTACHMENT = /https:\/\/github\.com\/user-attachments\/files\/\d+\/[^\s)\]>"'`]+/g;
// The issue form's fields (ISSUE_TEMPLATE/bug.yml), as GitHub renders them.
const FIELDS = {
    version: 'App version',
    device: 'Phone, processor, Android version',
    stage: 'Where it goes wrong',
    what: 'What happens',
    logs: 'Logs',
};
// The reply to a report without logs. Its author cannot reopen what the bot closed, so the
// reply says what does: a comment (or an edit) with the logs.
function noLogsReply(repository, closed) {
    const reply = `This report has no logs, and without them we can hardly tell what went wrong. Right after the problem, before opening the app again: long-press iDroid's icon → **Settings** → **Feedback and diagnostics** → **Share logs**, and drop the ZIP file into a comment here.

Questions and ideas go to [Discussions](https://github.com/${repository}/discussions); most stuck first boots are answered in the [known issues](https://github.com/${repository}/blob/main/KNOWN-ISSUES.md).`;
    return closed ? `${reply}\n\nClosing until the logs are here: reply with them, and it is reopened and looked at.` : reply;
}

function hash(value) {
    return createHash('sha256').update(JSON.stringify(value)).digest('hex');
}

function isBot(user) {
    return user?.type === 'Bot' || Boolean(user?.login && user.login.endsWith('[bot]'));
}

function botLogins(env) {
    return (env.TRIAGE_BOT_LOGINS || 'github-actions[bot]').split(',').map(login => login.trim()).filter(Boolean);
}

function isOurBot(user, env) {
    return isBot(user) && botLogins(env).includes(user.login);
}

function labelNames(issue) {
    return (issue.labels || []).map(label => typeof label === 'string' ? label : label.name);
}

function clip(text, limit) {
    const value = text ?? '';
    return value.length > limit ? `${value.slice(0, limit)}\n[… ${value.length - limit} more characters]` : value;
}

// The reporter's own words are what a new triage answers; others' comments are context only.
function authorComments(issue, comments) {
    return comments.filter(comment => !isBot(comment.user) && comment.user?.login === issue.user?.login);
}

// The title counts as its author last wrote it (timeline.authorTitle): the author correcting
// it asks for a new triage, a maintainer tidying it does not.
function inputId(issue, comments, title = issue.title) {
    return hash([
        VERSION, title ?? '', issue.body ?? '',
        authorComments(issue, comments).map(comment => [comment.id, comment.body ?? '']),
    ]);
}

// A triage comment is "pending" while the closing it announces has not happened yet; it is
// rewritten as "closed" once it has. A pending one does not count as a published triage: a
// run by hand finishes it, in the same comment.
function marker(id, state = 'done') {
    return `<!-- ${MARKER}:v${VERSION}:${id}${state === 'done' ? '' : `:${state}`} -->`;
}

function triageComments(comments, env) {
    return comments.filter(comment =>
        isOurBot(comment.user, env)
        && (comment.body || '').includes(SIGNATURE)
        && (comment.body || '').includes(`<!-- ${MARKER}:`)
    ).sort((left, right) =>
        Date.parse(right.created_at || 0) - Date.parse(left.created_at || 0) || right.id - left.id
    );
}

// The stale rule's closing comments carry the marker too (so a reply reopens what they closed),
// but they answer nothing: they are not a triage, a round, or a question asked.
function isStaleComment(comment) {
    return /:(stale|stale-pending) -->/.test(comment.body || '');
}

function answers(comments, env) {
    return triageComments(comments, env).filter(comment => !isStaleComment(comment));
}

function hasTriage(comments, id, env) {
    return triageComments(comments, env).some(comment =>
        comment.body.includes(marker(id)) || comment.body.includes(marker(id, 'closed')));
}

function pendingTriage(comments, id, env) {
    return triageComments(comments, env).find(comment => comment.body.includes(marker(id, 'pending')));
}

function hasLogs(issue, comments) {
    return LOGS.test(issue.body || '') || authorComments(issue, comments).some(comment => LOGS.test(comment.body || ''));
}

function attachments(issue, comments) {
    const texts = [issue.body || '', ...authorComments(issue, comments).map(comment => comment.body || '')];
    const urls = texts.flatMap(text => text.match(ATTACHMENT) || []);
    return [...new Set(urls)].slice(0, MAX_ATTACHMENTS);
}

function parseFields(body) {
    const fields = {};
    for (const [key, heading] of Object.entries(FIELDS)) {
        const escaped = heading.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
        const match = new RegExp(`^###[ \\t]*${escaped}[ \\t]*$([\\s\\S]*?)(?=^###\\s|(?![\\s\\S]))`, 'm').exec(body || '');
        const value = match ? match[1].trim() : '';
        fields[key] = value && value !== '_No response_' ? clip(value, MAX_COMMENT_CONTEXT) : null;
    }
    return fields;
}

function closedByBot(issue, env) {
    return issue.state === 'closed' && isOurBot(issue.closed_by, env);
}

// The bot closed it (a triage, a report without logs, or the old week without logs), and its
// author wrote since: a comment after the closing, or an edit that changed what the bot last
// answered (the logs edited into the report).
function reopenable(issue, comments, env, timeline) {
    if (!closedByBot(issue, env)) return false;
    const closedAt = Date.parse(issue.closed_at || 0);
    if (authorComments(issue, comments).some(comment => Date.parse(comment.created_at || 0) > closedAt)) return true;
    const last = triageComments(comments, env)[0];
    const id = inputId(issue, comments, timeline?.authorTitle ?? issue.title);
    return Boolean(last) && !last.body.includes(`<!-- ${MARKER}:v${VERSION}:${id}`);
}

// What keeps the bot out of an issue altogether: neither triage nor the logs rule touch it.
// The stale rule also works in threads the project answered (projectThreads), where a person
// put the label on.
function projectAnswered(comments) {
    return comments.some(comment => !isBot(comment.user) && PROJECT.includes(comment.author_association));
}

function exemptReason(issue, comments, timeline, { projectThreads = false } = {}) {
    if (issue.pull_request) return 'it is a pull request';
    if (isBot(issue.user)) return 'a bot opened it';
    if (PROJECT.includes(issue.author_association)) return 'the project opened it';
    if (issue.locked) return 'it is locked';
    if (labelNames(issue).includes('bot-skip')) return 'it has the bot-skip label';
    if (!projectThreads && projectAnswered(comments)) return 'the project has answered in the thread';
    if (timeline?.tracking) return TRACKING;
    // Only a person can reopen what the bot closed (its author cannot): leave that to them.
    if (issue.state === 'open' && timeline?.reopenedByPerson) return 'a person reopened it after the bot closed it';
    return null;
}

function skipReason(issue, comments, { skipError = false, env = process.env, timeline } = {}) {
    const exempt = exemptReason(issue, comments, timeline);
    if (exempt) return exempt;
    if (skipError && labelNames(issue).includes(TRIAGE_LABELS.error.name)) return `it has the ${TRIAGE_LABELS.error.name} label`;
    if (answers(comments, env).length >= MAX_ROUNDS) return `it was triaged ${MAX_ROUNDS} times already`;
    if (issue.state !== 'open') return reopenable(issue, comments, env, timeline) ? null : 'it is closed';
    return null;
}

function parseNumber(value) {
    if (typeof value === 'number') return Number.isSafeInteger(value) && value > 0 ? value : null;
    if (typeof value === 'string' && /^\d+$/.test(value.trim())) {
        const parsed = Number(value.trim());
        return Number.isSafeInteger(parsed) && parsed > 0 ? parsed : null;
    }
    return null;
}

function parsePositiveInt(value, fallback, label) {
    if (value === undefined || value === null || String(value).trim() === '') return fallback;
    const parsed = parseNumber(String(value));
    if (!parsed) throw new Error(`Invalid ${label}`);
    return parsed;
}

function issueRequest(context, env = process.env) {
    const raw = env.ISSUE_NUMBER !== undefined && String(env.ISSUE_NUMBER).trim() !== ''
        ? env.ISSUE_NUMBER
        : context.payload?.issue?.number;
    const number = parseNumber(typeof raw === 'number' ? raw : String(raw ?? ''));
    if (!number) throw new Error('Invalid issue number');
    return { ...context.repo, issue_number: number };
}

function skip(core, reason) {
    core.info(`Skipping issue triage: ${reason}.`);
    core.setOutput('skip_reason', reason);
    return { skipped: true, reason };
}

async function listComments(github, repo, number) {
    return github.paginate(github.rest.issues.listComments, { ...repo, issue_number: number, per_page: 100 });
}

// GraphQL names a bot without the "[bot]" REST adds to its login.
function sameLogin(left, right) {
    const plain = login => String(login ?? '').replace(/\[bot\]$/, '');
    return Boolean(left) && plain(left) === plain(right);
}

// What only the issue's timeline tells, in one query:
// - tracking: other issues were closed as duplicates of this one. It tracks a problem for
//   all of them, and only a person may decide what happens to it.
// - reopenedByPerson: the last closing was the bot's (a triage, or the week without logs),
//   and someone other than the bot reopened it since.
// - authorTitle: the title as its author last wrote it, through any renaming by others.
// - canonical: the issue this one was closed as a duplicate of (Issue.duplicateOf), if it is
//   in this repository. Only the canonical issue's timeline has the MarkedAsDuplicateEvent.
// - labeled: for each label, when it was last added and whether the bot added it.
async function readTimeline(github, request, issue, env) {
    const data = await github.graphql(`query($owner: String!, $repo: String!, $number: Int!) {
        repository(owner: $owner, name: $repo) {
            issue(number: $number) {
                duplicateOf { number repository { nameWithOwner } }
                timelineItems(last: 100, itemTypes: [MARKED_AS_DUPLICATE_EVENT, CLOSED_EVENT, REOPENED_EVENT, RENAMED_TITLE_EVENT, LABELED_EVENT]) {
                    nodes {
                        __typename
                        ... on LabeledEvent { createdAt actor { login } label { name } }
                        ... on MarkedAsDuplicateEvent { canonical { ... on Issue { number } } }
                        ... on ClosedEvent { actor { login } }
                        ... on ReopenedEvent { actor { login } }
                        ... on RenamedTitleEvent { actor { login } previousTitle currentTitle }
                    }
                }
            }
        }
    }`, { owner: request.owner, repo: request.repo, number: request.issue_number });
    const nodes = data?.repository?.issue?.timelineItems?.nodes ?? [];
    const duplicateOf = data?.repository?.issue?.duplicateOf;
    const canonical = duplicateOf?.repository?.nameWithOwner?.toLowerCase() === `${request.owner}/${request.repo}`.toLowerCase()
        ? duplicateOf.number : null;
    const bot = login => botLogins(env).some(name => sameLogin(name, login));
    let tracking = false;
    let closedByBotLast = false;
    let reopenedByPerson = false;
    let authorTitle = null;
    const labeled = {};
    for (const node of nodes) {
        if (node?.__typename === 'LabeledEvent') {
            if (node.label?.name) labeled[node.label.name] = { at: node.createdAt, byBot: bot(node.actor?.login) };
        } else if (node?.__typename === 'MarkedAsDuplicateEvent') {
            tracking ||= node.canonical?.number === request.issue_number;
        } else if (node?.__typename === 'ClosedEvent') {
            closedByBotLast = bot(node.actor?.login);
            reopenedByPerson = false;
        } else if (node?.__typename === 'ReopenedEvent') {
            reopenedByPerson = closedByBotLast && !bot(node.actor?.login);
        } else if (node?.__typename === 'RenamedTitleEvent') {
            authorTitle ??= node.previousTitle;
            if (sameLogin(node.actor?.login, issue.user?.login)) authorTitle = node.currentTitle;
        }
    }
    return { tracking, reopenedByPerson, authorTitle: authorTitle ?? issue.title, canonical, labeled };
}

async function loadIssue(github, request, env) {
    const { data: issue } = await github.rest.issues.get(request);
    const comments = await listComments(github, { owner: request.owner, repo: request.repo }, request.issue_number);
    return { issue, comments, timeline: await readTimeline(github, request, issue, env) };
}

function threadId(thread) {
    return inputId(thread.issue, thread.comments, thread.timeline.authorTitle);
}

async function needsTriage(github, repo, issue, env, options = {}) {
    if (issue.pull_request) return { eligible: false, reason: 'it is a pull request' };
    let live = issue;
    // A listing leaves closed_by out; only a closed issue needs it.
    if (live.state !== 'open' && live.closed_by === undefined) {
        ({ data: live } = await github.rest.issues.get({ ...repo, issue_number: issue.number }));
    }
    if (live.state !== 'open' && !closedByBot(live, env)) return { eligible: false, reason: 'it is closed' };
    const comments = await listComments(github, repo, live.number);
    // What the issue and its comments settle is checked before the timeline is asked.
    const early = skipReason(live, comments, { ...options, env });
    if (early) return { eligible: false, reason: early };
    // The sweep answers reporters. An issue it never triaged (one older than the triage, or
    // whose event was missed) is taken up when it is new or its author wrote in the window,
    // not because someone else commented on it.
    if (options.since && !triageComments(comments, env).length
        && Date.parse(live.created_at || 0) < Date.parse(options.since)
        && !authorComments(live, comments).some(comment => Date.parse(comment.created_at || 0) >= Date.parse(options.since))) {
        return { eligible: false, reason: 'nothing new from its author' };
    }
    const timeline = await readTimeline(github, { ...repo, issue_number: live.number }, live, env);
    const reason = skipReason(live, comments, { ...options, env, timeline });
    if (reason) return { eligible: false, reason };
    if (hasTriage(comments, threadId({ issue: live, comments, timeline }), env)) {
        return { eligible: false, reason: 'these inputs have already been triaged' };
    }
    // A report without logs is not worth a triage: the logs rule closes it instead, and keeps
    // it closed until its author comes back with them.
    if (!hasLogs(live, comments)) {
        return live.state === 'open'
            ? { eligible: false, noLogs: true, reason: 'it has no logs' }
            : { eligible: false, reason: 'it still has no logs' };
    }
    return { eligible: true };
}

function describe(core, number, check) {
    core.info(check.eligible ? `Selected issue #${number} for triage.`
        : check.noLogs ? `Selected issue #${number} for closing: it has no logs.`
        : `Skipping issue #${number}: ${check.reason}.`);
}

async function discoverTriage({ github, context, core, env = process.env, now = Date.now() }) {
    const select = (issues, noLogs, skipped) => {
        if (!issues.length) core.info('No issue needs triage.');
        core.setOutput('issues', JSON.stringify(issues));
        core.setOutput('no_logs', JSON.stringify(noLogs));
        return { issues, noLogs, skipped };
    };
    const one = async (number, options) => {
        const { data: issue } = await github.rest.issues.get({ ...context.repo, issue_number: number });
        const check = await needsTriage(github, context.repo, issue, env, options);
        describe(core, number, check);
        return select(check.eligible ? [number] : [], check.noLogs ? [number] : [],
            check.eligible || check.noLogs ? [] : [{ number, reason: check.reason }]);
    };

    const release = await releaseFor(github, context.repo, env);
    if (release) return discoverRelease({ github, context, core, env, release, select });

    const raw = env.ISSUE_NUMBER === undefined || env.ISSUE_NUMBER === null ? '' : String(env.ISSUE_NUMBER).trim();
    if (raw) {
        const number = parseNumber(raw);
        if (!number) throw new Error('Invalid issue number');
        return one(number, { skipError: false });
    }

    if (context.eventName === 'issues') {
        const issue = context.payload.issue;
        const number = parseNumber(issue?.number);
        if (!number) throw new Error('Invalid issue number');
        // An edit or a reopening by someone else (a maintainer retitling it) asks nothing new.
        if (context.payload.action !== 'opened' && context.payload.sender?.login !== issue.user?.login) {
            const reason = `${context.payload.action} by someone other than its author`;
            core.info(`Skipping issue #${number}: ${reason}.`);
            return select([], [], [{ number, reason }]);
        }
        return one(number, { skipError: true });
    }

    const limit = parsePositiveInt(env.MAX_TRIAGES_PER_SWEEP, DEFAULT_MAX_TRIAGES, 'MAX_TRIAGES_PER_SWEEP');
    const hours = parsePositiveInt(env.SWEEP_HOURS, DEFAULT_SWEEP_HOURS, 'SWEEP_HOURS');
    const since = new Date(now - hours * 3600 * 1000).toISOString();
    const issues = await github.paginate(github.rest.issues.listForRepo, {
        ...context.repo,
        state: 'all',
        since,
        sort: 'updated',
        direction: 'desc',
        per_page: 100,
    });
    const selected = [];
    const noLogs = [];
    const skipped = [];
    for (const issue of issues) {
        if (issue.pull_request) continue;
        // The cap is on the model's runs; closing a report without logs costs none.
        if (selected.length >= limit) {
            core.info(`Reached the sweep's cap (${limit}); the rest wait for the next sweep.`);
            break;
        }
        const check = await needsTriage(github, context.repo, issue, env, { skipError: true, since });
        describe(core, issue.number, check);
        if (check.eligible) selected.push(issue.number);
        else if (check.noLogs) noLogs.push(issue.number);
        else skipped.push({ number: issue.number, reason: check.reason });
    }
    return select(selected, noLogs, skipped);
}

async function listReleases(github, repo) {
    const { data } = await github.rest.repos.listReleases({ ...repo, per_page: 20 });
    return data.filter(release => !release.draft).map(release => ({
        tag: release.tag_name,
        published_at: release.published_at,
        prerelease: release.prerelease,
        url: release.html_url,
    }));
}

// A release (RELEASE_TAG) looks again at the open reports the bot answered on an older version:
// what the release fixed can close now. Only a form version that is readable and older than
// the release qualifies, as only that can close as fixed; a report triaged since the release
// has had its answer.
function releaseReason(issue, comments, release, env) {
    if (release.prerelease) return `${release.tag} is a prerelease`;
    const version = formVersion(issue.body);
    if (!version) return 'its form gives no readable version';
    if (!olderThan(version, release.tag)) return `it was reported on ${release.tag} or later`;
    if (!hasLogs(issue, comments)) return 'it has no logs';
    // A pending comment is an attempt whose closing failed, not an answer: a retry finishes it.
    const triaged = answers(comments, env).filter(comment => !/:pending -->/.test(comment.body));
    if (!triaged.length) return 'the bot never triaged it';
    const published = Date.parse(release.published_at || 0);
    if (triaged.some(comment => Date.parse(comment.created_at || 0) >= published)) return `it was triaged since ${release.tag}`;
    return null;
}

async function releaseFor(github, repo, env) {
    const tag = String(env.RELEASE_TAG ?? '').trim();
    if (!tag) return null;
    const release = (await listReleases(github, repo)).find(item => item.tag === tag);
    if (!release) throw new Error(`RELEASE_TAG ${tag} is not a published release`);
    return release;
}

async function discoverRelease({ github, context, core, env, release, select }) {
    if (release.prerelease) {
        core.info(`${release.tag} is a prerelease: nothing to look at again.`);
        return select([], [], []);
    }
    const limit = parsePositiveInt(env.MAX_TRIAGES_PER_RELEASE, DEFAULT_MAX_RELEASE_TRIAGES, 'MAX_TRIAGES_PER_RELEASE');
    const raw = String(env.ISSUE_NUMBER ?? '').trim();
    const only = raw ? parseNumber(raw) : null;
    if (raw && !only) throw new Error('Invalid issue number');
    const candidates = [];
    if (only) {
        candidates.push((await github.rest.issues.get({ ...context.repo, issue_number: only })).data);
    } else {
        for (const label of [TRIAGE_LABELS.bug.name, TRIAGE_LABELS.needs_info.name]) {
            candidates.push(...await github.paginate(github.rest.issues.listForRepo, {
                ...context.repo, state: 'open', labels: label, per_page: 100,
            }));
        }
        candidates.sort((left, right) => left.number - right.number);
    }
    const seen = new Set();
    const selected = [];
    const skipped = [];
    for (const issue of candidates) {
        if (issue.pull_request || seen.has(issue.number)) continue;
        seen.add(issue.number);
        if (selected.length >= limit) {
            core.info(`Reached the release's cap (${limit}); the rest stay as they are.`);
            break;
        }
        const options = { skipError: !only, env };
        const comments = await listComments(github, context.repo, issue.number);
        let reason = skipReason(issue, comments, options) ?? releaseReason(issue, comments, release, env);
        if (!reason) {
            const timeline = await readTimeline(github, { ...context.repo, issue_number: issue.number }, issue, env);
            reason = skipReason(issue, comments, { ...options, timeline });
        }
        if (reason) {
            core.info(`Skipping issue #${issue.number}: ${reason}.`);
            skipped.push({ number: issue.number, reason });
        } else {
            core.info(`Selected issue #${issue.number} to look at again for ${release.tag}.`);
            selected.push(issue.number);
        }
    }
    return select(selected, [], skipped);
}

async function prepareTriage({ github, context, core, env = process.env }) {
    core.setOutput('should_triage', 'false');
    const request = issueRequest(context, env);
    const thread = await loadIssue(github, request, env);
    const { issue, comments, timeline } = thread;
    const release = await releaseFor(github, context.repo, env);
    // Another run may have triaged this issue, or failed at it, since the discovery.
    const reason = skipReason(issue, comments, { skipError: env.RETRY_ERROR !== 'true', env, timeline })
        ?? (release ? releaseReason(issue, comments, release, env) : null);
    if (reason) return skip(core, reason);
    const id = threadId(thread);
    // A release looks again at inputs already answered; that is its point.
    if (!release && hasTriage(comments, id, env)) return skip(core, 'these inputs have already been triaged');
    if (!hasLogs(issue, comments)) return skip(core, 'it has no logs');

    // A pending triage of these same inputs is this one's failed attempt, not an earlier answer.
    const earlier = answers(comments, env).filter(comment => !comment.body.includes(marker(id, 'pending')));
    const previous = earlier[0];
    const snapshot = {
        version: VERSION,
        repository: `${request.owner}/${request.repo}`,
        input_id: id,
        mode: release ? 'release' : issue.state !== 'open' ? 'after_close' : earlier.length ? 'follow_up' : 'initial',
        release: release ? { tag: release.tag, url: release.url } : null,
        issue: {
            number: issue.number,
            title: issue.title,
            body: clip(issue.body, MAX_BODY),
            author: issue.user?.login ?? '',
            state: issue.state,
            created_at: issue.created_at,
            closed_at: issue.closed_at ?? null,
            labels: labelNames(issue),
            url: issue.html_url,
        },
        fields: parseFields(issue.body),
        has_logs: hasLogs(issue, comments),
        attachments: attachments(issue, comments),
        comments: comments.filter(comment => !isBot(comment.user)).map(comment => ({
            author: comment.user?.login ?? '',
            by_reporter: comment.user?.login === issue.user?.login,
            association: comment.author_association,
            created_at: comment.created_at,
            body: clip(comment.body, MAX_COMMENT_CONTEXT),
        })),
        previous_triage: previous ? { created_at: previous.created_at, body: clip(previous.body, MAX_COMMENT_CONTEXT) } : null,
        releases: await listReleases(github, context.repo),
    };
    const dir = path.join(env.RUNNER_TEMP, 'idroid-issue-triage');
    fs.mkdirSync(dir, { recursive: true });
    const contextPath = path.join(dir, 'context.json');
    fs.writeFileSync(contextPath, JSON.stringify(snapshot, null, 2));
    core.setOutput('dir', dir);
    core.setOutput('context_path', contextPath);
    core.setOutput('should_triage', 'true');
    return snapshot;
}

function requireObject(value, label) {
    if (!value || typeof value !== 'object' || Array.isArray(value)) throw new Error(`${label} must be an object`);
}

function requireText(value, label) {
    if (typeof value !== 'string' || !value.trim()) throw new Error(`${label} must be non-empty text`);
}

function requireTexts(value, label) {
    if (!Array.isArray(value)) throw new Error(`${label} must be an array`);
    value.forEach((item, index) => requireText(item, `${label}[${index}]`));
}

function validateResult(raw, { number, releases }) {
    let result;
    try {
        // One fence around the object is tolerated; anything else around it is not.
        result = JSON.parse(raw.trim().replace(/^```(?:json)?\s*\n([\s\S]*)\n```$/, '$1'));
    } catch {
        throw new Error('The result is not JSON');
    }
    requireObject(result, 'result');
    if (!LANGUAGES.includes(result.language)) throw new Error('language must be en or zh');
    if (!CATEGORIES.includes(result.category)) throw new Error('category is invalid');
    if (!CONFIDENCES.includes(result.confidence)) throw new Error('confidence is invalid');
    requireText(result.summary, 'summary');
    requireTexts(result.evidence, 'evidence');
    requireText(result.comment, 'comment');
    if (result.comment.length > MAX_COMMENT) throw new Error(`comment is longer than ${MAX_COMMENT} characters`);
    if (result.reported_version !== null && typeof result.reported_version !== 'string') {
        throw new Error('reported_version must be text or null');
    }
    if (!Array.isArray(result.references) || result.references.length > 20
        || !result.references.every(reference => Number.isSafeInteger(reference) && reference > 0)) {
        throw new Error('references must be at most 20 issue numbers');
    }
    if (result.category === 'duplicate') {
        if (!Number.isSafeInteger(result.duplicate_of) || result.duplicate_of < 1) throw new Error('duplicate_of must be an issue number');
        if (result.duplicate_of === number) throw new Error('An issue cannot be a duplicate of itself');
    } else if (result.duplicate_of !== null) {
        throw new Error('duplicate_of is only for a duplicate');
    }
    if (result.category === 'fixed') {
        if (!releases.some(release => release.tag === result.fixed_in)) throw new Error('fixed_in must name a published release');
    } else if (result.category === 'fixed_on_main') {
        if (result.fixed_in !== 'main') throw new Error('fixed_in must be main for fixed_on_main');
    } else if (result.fixed_in !== null) {
        throw new Error('fixed_in is only for fixed and fixed_on_main');
    }
    if (CLOSE_REASONS[result.category] && result.confidence === 'high' && !result.evidence.length) {
        throw new Error('A high-confidence answer that closes needs evidence');
    }
    return result;
}

function closableCategories(env) {
    const raw = env.TRIAGE_CLOSE === undefined || env.TRIAGE_CLOSE === null ? '' : String(env.TRIAGE_CLOSE).trim();
    if (!raw) return Object.keys(CLOSE_REASONS);
    if (raw === 'none') return [];
    const categories = raw.split(',').map(category => category.trim()).filter(Boolean);
    for (const category of categories) {
        if (!CLOSE_REASONS[category]) throw new Error(`Invalid ISSUE_TRIAGE_CLOSE category: ${category}`);
    }
    return categories;
}

function parseVersion(value) {
    const match = /^v?(\d+(?:\.\d+)*)$/.exec(String(value ?? '').trim());
    return match ? match[1].split('.').map(Number) : null;
}

function compareVersions(left, right) {
    const a = parseVersion(left);
    const b = parseVersion(right);
    if (!a || !b) return null;
    for (let index = 0; index < Math.max(a.length, b.length); index++) {
        const difference = (a[index] ?? 0) - (b[index] ?? 0);
        if (difference) return Math.sign(difference);
    }
    return 0;
}

function olderThan(reported, release) {
    return compareVersions(reported, release) === -1;
}

// The version the form gives, read the way a person would only where it is unambiguous:
// "0.6", "v0.7.1", "V.0.7.1", "iDroid 0.6". Anything else ("0.71", "0,5", "latest") is null.
function formVersion(body) {
    const text = (parseFields(body).version ?? '').replace(/^idroid\s+/i, '').replace(/^v\.?\s*/i, '');
    return parseVersion(text) ? text : null;
}

// "fixed" closes only what the report itself shows to be older than the release: the form's
// version, readable, older than the fix, and the same as the one the model went by. A model
// that misread the version, or a report that gives none, leaves the issue open.
function fixedForReport(result, issue) {
    const reported = formVersion(issue.body);
    return reported !== null && olderThan(reported, result.fixed_in)
        && compareVersions(reported, result.reported_version) === 0;
}

// What the answer does to the live issue. Everything here is checked again, whatever the
// model said: a medium or low confidence, a category ISSUE_TRIAGE_CLOSE leaves out, a
// duplicate of an issue that is not tracking anything, or a fix the report does not show to
// be newer than its version only comments and labels.
function decide(result, live, target, env) {
    let close = Boolean(CLOSE_REASONS[result.category]) && result.confidence === 'high'
        && closableCategories(env).includes(result.category);
    if (close && result.category === 'duplicate' && !(target.state === 'open' || target.state_reason === 'completed')) {
        close = false;
    }
    if (close && result.category === 'fixed' && !fixedForReport(result, live.issue)) close = false;
    const wasClosed = live.issue.state !== 'open';
    return {
        close: close && !wasClosed,
        keepClosed: close && wasClosed,
        reopen: !close && wasClosed,
        stateReason: CLOSE_REASONS[result.category] ?? null,
        label: TRIAGE_LABELS[result.category].name,
        // A report reaches triage with its logs: whatever asked for them is answered.
        logs: 'remove',
    };
}

function sanitize(text, repository) {
    const allowed = `https://github.com/${repository}`;
    return text
        .replaceAll(SIGNATURE, 'iDroid Bot')
        // No raw HTML: no hidden markers, no images loaded from elsewhere.
        .replace(/</g, '&lt;')
        // No notifications: GitHub notifies whoever an @name names.
        .replace(/(^|[^\w`])@(?=[A-Za-z0-9])/g, '$1@\u200b')
        // Links go to this repository only; anything else stays visible but not clickable.
        .replace(/\b(?:https?:\/\/|www\.)[^\s)\]>`]+/g, url => url === allowed || url.startsWith(`${allowed}/`)
            || url.startsWith(`${allowed}#`) ? url : `\`\`${url}\`\``);
}

const TEXT = {
    en: {
        categories: {
            bug: 'bug report', needs_info: 'needs more information', duplicate: 'duplicate', fixed: 'fixed in a release',
            fixed_on_main: 'fixed on main', unsupported: 'device not supported', feature_request: 'feature request',
            question: 'question', invalid: 'nothing to act on',
        },
        confidence: { high: 'high', medium: 'medium', low: 'low' },
        footer: (category, confidence) =>
            `<sub>Automated triage by iDroid Bot: ${category}, ${confidence} confidence. A maintainer may change it.</sub>`,
        verb: kept => kept ? 'This stays closed' : 'Closing',
        close: {
            duplicate: ({ verb, duplicate, via }) => `${verb} as a duplicate of #${duplicate}${via ? ` (#${via} was closed as a duplicate of it)` : ''}, where this is followed; please follow it there. If yours is a different problem, reply here with logs and it will be looked at again.`,
            fixed: ({ verb, release }) => `${verb} as fixed in [${release.tag}](${release.url}). If it still happens on ${release.tag}, reply here with new logs and it will be looked at again.`,
            invalid: ({ verb }) => `${verb}, as there is nothing here to act on yet. If iDroid fails for you, reply here with what happens and the logs, and it will be looked at again.`,
            unsupported: ({ verb, links }) => `${verb}, as this device is below what iDroid needs (see the [known issues](${links.known})). If that is wrong, reply here with the logs and it will be looked at again.`,
            feature_request: ({ verb, links }) => `${verb} here: ideas go to [Discussions](${links.ideas}), as the issue form says.`,
            question: ({ verb, links }) => `${verb} here: questions go to [Discussions](${links.questions}), as the issue form says.`,
        },
    },
    zh: {
        categories: {
            bug: 'bug 报告', needs_info: '需要更多信息', duplicate: '重复', fixed: '已在发布版修复',
            fixed_on_main: '已在 main 修复', unsupported: '设备不支持', feature_request: '功能建议',
            question: '使用问题', invalid: '没有可处理的内容',
        },
        confidence: { high: '高', medium: '中', low: '低' },
        footer: (category, confidence) =>
            `<sub>iDroid Bot 自动分流：${category}，置信度${confidence}。维护者可能会调整这一结论。</sub>`,
        verb: kept => kept ? '继续保持关闭' : '关闭',
        close: {
            duplicate: ({ verb, duplicate, via }) => `${verb}：与 #${duplicate} 是同一个问题${via ? `（#${via} 已作为它的重复关闭）` : ''}，请在那里跟进。如果你遇到的是不同的问题，请在这里回复并附上日志，会重新评估。`,
            fixed: ({ verb, release }) => `${verb}：已在 [${release.tag}](${release.url}) 修复。如果在 ${release.tag} 上仍然出现，请在这里回复并附上新的日志，会重新评估。`,
            invalid: ({ verb }) => `${verb}：这里还没有可以处理的内容。如果 iDroid 出了问题，请在这里回复具体现象并附上日志，会重新评估。`,
            unsupported: ({ verb, links }) => `${verb}：这台设备达不到 iDroid 的要求（见[已知问题](${links.known})）。如果判断有误，请在这里回复并附上日志，会重新评估。`,
            feature_request: ({ verb, links }) => `${verb}：功能建议请发到 [Discussions](${links.ideas})，issue 表单里也这样说明。`,
            question: ({ verb, links }) => `${verb}：使用问题请发到 [Discussions](${links.questions})，issue 表单里也这样说明。`,
        },
    },
};

// A pending comment goes up before the closing it would announce, so it says nothing of it.
function renderComment(result, decision, { id, repository, releases, target }, { pending = false } = {}) {
    const text = TEXT[result.language];
    const parts = [sanitize(result.comment.trim(), repository)];
    const closes = !pending && (decision.close || decision.keepClosed);
    if (closes) {
        const release = releases.find(item => item.tag === result.fixed_in);
        const duplicate = target ?? result.duplicate_of;
        parts.push(text.close[result.category]({
            verb: text.verb(decision.keepClosed),
            duplicate,
            via: duplicate !== result.duplicate_of ? result.duplicate_of : null,
            release,
            links: {
                known: `https://github.com/${repository}/blob/main/KNOWN-ISSUES.md`,
                ideas: `https://github.com/${repository}/discussions/categories/ideas`,
                questions: `https://github.com/${repository}/discussions/categories/q-a`,
            },
        }));
    }
    parts.push(text.footer(text.categories[result.category], text.confidence[result.confidence]));
    parts.push(`${marker(id, pending ? 'pending' : closes ? 'closed' : 'done')}\n${SIGNATURE}`);
    return parts.join('\n\n');
}

async function ensureLabel(github, request, label) {
    try {
        await github.rest.issues.createLabel({ owner: request.owner, repo: request.repo, ...label });
    } catch (error) {
        if (error.status !== 422) throw error;
    }
}

// Labels are a view of the triage; never fail a published triage over them.
async function syncLabels(github, request, core, issue, { label, logs }) {
    const current = new Set(labelNames(issue));
    try {
        // Without a triage label of its own (label null), the triage labels stay as they are.
        for (const name of label ? TRIAGE_LABEL_NAMES : []) {
            if (name === label || !current.has(name)) continue;
            try {
                await github.rest.issues.removeLabel({ ...request, name });
            } catch (error) {
                if (error.status !== 404) throw error;
            }
        }
        const add = [];
        if (label && !current.has(label)) {
            await ensureLabel(github, request, Object.values(TRIAGE_LABELS).find(item => item.name === label));
            add.push(label);
        }
        if (logs === 'add' && !current.has(LOGS_LABEL.name)) {
            await ensureLabel(github, request, LOGS_LABEL);
            add.push(LOGS_LABEL.name);
        }
        if (add.length) await github.rest.issues.addLabels({ ...request, labels: add });
        if (logs === 'remove' && current.has(LOGS_LABEL.name)) {
            try {
                await github.rest.issues.removeLabel({ ...request, name: LOGS_LABEL.name });
            } catch (error) {
                if (error.status !== 404) throw error;
            }
        }
    } catch (error) {
        core.warning(`Could not update the triage labels: ${error.message}`);
    }
}

async function closeIssue(github, issue, stateReason, target) {
    await github.graphql(`mutation($issue: ID!, $reason: IssueClosedStateReason!, $duplicate: ID) {
        closeIssue(input: { issueId: $issue, stateReason: $reason, duplicateIssueId: $duplicate }) { issue { number } }
    }`, { issue: issue.node_id, reason: stateReason, duplicate: stateReason === 'DUPLICATE' ? target.node_id : null });
}

async function loadTarget(github, repo, number) {
    let target;
    try {
        ({ data: target } = await github.rest.issues.get({ ...repo, issue_number: number }));
    } catch (error) {
        if (error.status === 404 || error.status === 410) throw new Error(`duplicate_of #${number} does not exist`);
        throw error;
    }
    if (target.pull_request) throw new Error(`duplicate_of #${number} is a pull request`);
    return target;
}

// A target closed as a duplicate itself is followed to the issue it was closed into, a few
// steps at most, so a report closes into where the problem is followed now rather than
// staying open on a closed link. Stops at a loop, at this issue, or at an unmarked target.
const MAX_DUPLICATE_HOPS = 3;
async function resolveTarget(github, repo, target, number, env) {
    const seen = new Set([number, target.number]);
    let current = target;
    for (let hop = 0; hop < MAX_DUPLICATE_HOPS; hop++) {
        if (current.state !== 'closed' || current.state_reason !== 'duplicate') break;
        const { canonical } = await readTimeline(github, { ...repo, issue_number: current.number }, current, env);
        if (!canonical || seen.has(canonical)) break;
        let next;
        try {
            next = await loadTarget(github, repo, canonical);
        } catch {
            break;
        }
        seen.add(canonical);
        current = next;
    }
    return current;
}

function readSnapshot(request, env) {
    const file = path.join(env.TRIAGE_DIR || '', 'context.json');
    if (!env.TRIAGE_DIR || !fs.existsSync(file)) return null;
    const snapshot = JSON.parse(fs.readFileSync(file, 'utf8'));
    // The model ran beside this file and could have changed it: only the issue's number and
    // the input id are taken from it, and the id is checked against the live issue.
    if (snapshot.version !== VERSION || snapshot.repository !== `${request.owner}/${request.repo}`
        || snapshot.issue?.number !== request.issue_number || typeof snapshot.input_id !== 'string') {
        throw new Error('Invalid or modified triage context');
    }
    return snapshot;
}

// The title the model read counts too: whoever changed it, the answer may rest on the old one.
// (A changed snapshot title only makes the answer stale, never publishes anything.)
function staleReason(live, snapshot, env, release = null) {
    return skipReason(live.issue, live.comments, { env, timeline: live.timeline })
        ?? (threadId(live) !== snapshot.input_id || live.issue.title !== snapshot.issue.title
            ? 'the issue changed during triage' : null)
        ?? (release ? releaseReason(live.issue, live.comments, release, env)
            : hasTriage(live.comments, snapshot.input_id, env) ? 'these inputs have already been triaged' : null);
}

async function publishTriage({ github, context, core, env = process.env }) {
    core.setOutput('published', 'false');
    const request = issueRequest(context, env);
    const snapshot = readSnapshot(request, env);
    if (!snapshot) return skip(core, 'nothing was triaged');
    const live = await loadIssue(github, request, env);
    const release = await releaseFor(github, context.repo, env);
    const reason = staleReason(live, snapshot, env, release);
    if (reason) return skip(core, reason);

    const resultPath = path.join(env.TRIAGE_DIR, 'result.json');
    const raw = fs.existsSync(resultPath) ? fs.readFileSync(resultPath, 'utf8') : '';
    if (!raw.trim()) throw new Error('The model gave no answer');
    const releases = await listReleases(github, context.repo);
    const result = validateResult(raw, { number: request.issue_number, releases });
    const named = result.category === 'duplicate' ? await loadTarget(github, context.repo, result.duplicate_of) : null;
    const target = named && await resolveTarget(github, context.repo, named, request.issue_number, env);
    const decision = decide(result, live, target, env);
    // A release's second look says something only when it closes, and closes only what the
    // release can have changed (a fix, or a duplicate opened since): the reporter has had the
    // rest of the answer already.
    if (release && !(decision.close && RELEASE_CLOSES.includes(result.category))) {
        await core.summary.addRaw(`#${request.issue_number}: ${result.category} (${result.confidence}) for ${release.tag}, unchanged\n\n${result.summary}`).write();
        return skip(core, `${release.tag} closes nothing here (${result.category}, ${result.confidence})`);
    }
    const parts = { id: snapshot.input_id, repository: `${request.owner}/${request.repo}`, releases, target: target?.number };
    const body = renderComment(result, decision, parts);

    // The last freshness check stays next to the writes.
    const latest = await loadIssue(github, request, env);
    const latestReason = staleReason(latest, snapshot, env, release);
    if (latestReason) return skip(core, latestReason);
    // A pending comment of these inputs is an earlier attempt whose closing failed: it is
    // finished in place rather than answered again.
    const pending = pendingTriage(latest.comments, snapshot.input_id, env);
    const repo = { owner: request.owner, repo: request.repo };
    const write = async (text, existing) => existing
        ? (await github.rest.issues.updateComment({ ...repo, comment_id: existing.id, body: text })).data
        : (await github.rest.issues.createComment({ ...request, body: text })).data;
    if (decision.reopen) await github.rest.issues.update({ ...request, state: 'open' });
    let comment;
    if (decision.close) {
        // The comment announces the closing only once it has happened. If closing fails, the
        // comment stays pending (it says nothing of closing), the run fails and is marked
        // triage:error, and a run by hand finishes it.
        comment = await write(renderComment(result, decision, parts, { pending: true }), pending);
        // A release's closing keeps the label it found (triage:bug, triage:needs-info) until it
        // has closed, so a failed one stays among what a retry for that release looks at.
        if (!release) await syncLabels(github, request, core, latest.issue, decision);
        await closeIssue(github, latest.issue, decision.stateReason, target);
        if (release) await syncLabels(github, request, core, latest.issue, decision);
        comment = await write(body, comment);
    } else {
        comment = await write(body, pending);
        await syncLabels(github, request, core, latest.issue, decision);
    }
    core.setOutput('published', 'true');
    core.setOutput('comment_url', comment.html_url);
    const outcome = decision.close ? 'closed' : decision.keepClosed ? 'kept closed' : decision.reopen ? 'reopened' : 'left open';
    core.setOutput('category', result.category);
    core.setOutput('outcome', outcome);
    await core.summary.addRaw(`#${request.issue_number}: ${result.category} (${result.confidence}), ${outcome}\n\n${body}`).write();
    return { comment, decision, result };
}

// Runs only when a triage of these inputs failed. An issue that changed since, or that the
// project has answered, belongs to another run or to a person.
async function markTriageError({ github, context, core, env = process.env }) {
    // A release's second look that failed leaves the issue as its last triage left it.
    if (String(env.RELEASE_TAG ?? '').trim()) return skip(core, 'a release\'s second look failed; the issue stays as it was');
    const request = issueRequest(context, env);
    const live = await loadIssue(github, request, env);
    // A snapshot the model broke must not keep the error label off, or the sweeps retry forever.
    let snapshot = null;
    try {
        snapshot = readSnapshot(request, env);
    } catch (error) {
        core.warning(`Ignoring the triage context: ${error.message}`);
    }
    const reason = skipReason(live.issue, live.comments, { env, timeline: live.timeline })
        ?? (snapshot && threadId(live) !== snapshot.input_id ? 'the issue changed since the failed triage' : null);
    if (reason) return skip(core, reason);
    await syncLabels(github, request, core, live.issue, { label: TRIAGE_LABELS.error.name, logs: 'keep' });
    return { labeled: TRIAGE_LABELS.error.name };
}

// Closes a report without logs, the way a triage closes: the reply goes up pending (saying
// nothing of closing), the issue is closed, and the reply is finished then. A closing that
// fails leaves the reply pending, and the next run finishes it in the same comment.
async function closeForLogs(github, core, request, thread, env) {
    const { issue, comments, timeline } = thread;
    const reason = exemptReason(issue, comments, timeline)
        ?? (issue.state !== 'open' ? 'it is closed' : null)
        ?? (hasLogs(issue, comments) ? 'it has logs' : null);
    if (reason) {
        core.info(`Leaving issue #${request.issue_number} open: ${reason}.`);
        return false;
    }
    const repository = `${request.owner}/${request.repo}`;
    const repo = { owner: request.owner, repo: request.repo };
    const id = threadId(thread);
    const reply = closed => `${noLogsReply(repository, closed)}\n\n${marker(id, closed ? 'closed' : 'pending')}\n${SIGNATURE}`;
    const pending = pendingTriage(comments, id, env);
    const { data: comment } = pending
        ? await github.rest.issues.updateComment({ ...repo, comment_id: pending.id, body: reply(false) })
        : await github.rest.issues.createComment({ ...request, body: reply(false) });
    await syncLabels(github, request, core, issue, { label: TRIAGE_LABELS.needs_info.name, logs: 'add' });
    await closeIssue(github, issue, 'NOT_PLANNED', null);
    await github.rest.issues.updateComment({ ...repo, comment_id: comment.id, body: reply(true) });
    core.info(`Closed issue #${request.issue_number}: it has no logs.`);
    return true;
}

// The logs rule, in a job that may write. It closes the reports without logs discovery found
// (NO_LOGS), and on a sweep (SWEEP=true) the open ones labelled needs-logs too: an earlier
// triage's or a person's label. One given its logs since only loses the label; one whose
// thread the project answered in is left to the project.
async function handleLogs({ github, context, core, env = process.env }) {
    let listed;
    try {
        listed = JSON.parse(env.NO_LOGS || '[]');
    } catch {
        listed = null;
    }
    if (!Array.isArray(listed) || !listed.every(number => parseNumber(number))) throw new Error('Invalid NO_LOGS');
    const numbers = new Set(listed);
    if (env.SWEEP === 'true') {
        const labelled = await github.paginate(github.rest.issues.listForRepo, {
            ...context.repo, state: 'open', labels: LOGS_LABEL.name, per_page: 100,
        });
        for (const issue of labelled) if (!issue.pull_request) numbers.add(issue.number);
    }
    const closed = [];
    const failures = [];
    for (const number of numbers) {
        const request = { ...context.repo, issue_number: number };
        try {
            const thread = await loadIssue(github, request, env);
            if (thread.issue.state === 'open' && hasLogs(thread.issue, thread.comments)) {
                if (labelNames(thread.issue).includes(LOGS_LABEL.name)) {
                    await syncLabels(github, request, core, thread.issue, { label: null, logs: 'remove' });
                    core.info(`Issue #${number} has its logs now: ${LOGS_LABEL.name} removed.`);
                }
                continue;
            }
            if (await closeForLogs(github, core, request, thread, env)) closed.push(number);
        } catch (error) {
            failures.push(`#${number}: ${error.message}`);
        }
    }
    core.setOutput('closed', JSON.stringify(closed));
    if (failures.length) throw new Error(`Could not handle ${failures.join('; ')}`);
    return { closed };
}

const DAY = 24 * 3600 * 1000;

function staleDays(env) {
    const raw = String(env.STALE_DAYS ?? '').trim();
    return raw === 'none' ? null : parsePositiveInt(raw, DEFAULT_STALE_DAYS, 'STALE_DAYS');
}

const STALE_TEXT = {
    en: (days, closed) => `This has waited ${days} days for what was asked above.${closed ? ' Closing it until that is here: reply with it (for a failure, a fresh ZIP from long-press iDroid\'s icon → **Settings** → **Feedback and diagnostics** → **Share logs**), and it is reopened.' : ''}`,
    zh: (days, closed) => `这里等上面所问的内容已经 ${days} 天了。${closed ? '先关闭，等补充之后再看：请直接在这里回复（如果是故障，请长按 iDroid 图标 → **设置** → **反馈与诊断** → **分享日志**，附上新的 ZIP），回复后会重新打开。' : ''}`,
};

// The comments that ask the reporter for something: the bot's triages and the project's own.
function asks(comments, env) {
    const triaged = new Set(answers(comments, env).map(comment => comment.id));
    return comments.filter(comment => triaged.has(comment.id)
        || (!isBot(comment.user) && PROJECT.includes(comment.author_association)));
}

// Why an open report labelled triage:needs-info is not closed for waiting, or null when it is.
// The wait starts at the last ask (the label, a triage, a comment of the project's) and ends at
// any comment of its author's. In a thread the project answered, only a person's label asks:
// the bot's earlier label does not speak for a maintainer who took the thread over.
function waitReason(thread, env, now, days) {
    const { issue, comments, timeline } = thread;
    const label = TRIAGE_LABELS.needs_info.name;
    const exempt = exemptReason(issue, comments, timeline, { projectThreads: true });
    if (exempt) return exempt;
    if (issue.state !== 'open') return 'it is closed';
    if (!labelNames(issue).includes(label)) return `it is not labelled ${label}`;
    const added = timeline.labeled?.[label];
    if (projectAnswered(comments) && (!added || added.byBot)) return `the project answered, and no person labelled it ${label}`;
    const times = [issue.created_at, added?.at, ...asks(comments, env).map(comment => comment.created_at)]
        .map(time => Date.parse(time || 0)).filter(Number.isFinite);
    const askedAt = Math.max(...times);
    if (authorComments(issue, comments).some(comment => Date.parse(comment.created_at || 0) > askedAt)) {
        return 'its author answered since';
    }
    if (now - askedAt < days * DAY) return `it has waited less than ${days} days`;
    return null;
}

function staleLanguage(comments, env) {
    const last = asks(comments, env).at(-1);
    return /[㐀-鿿]/.test(last?.body ?? '') ? 'zh' : 'en';
}

// Closed the way the logs rule closes: the reply goes up pending (saying nothing of closing),
// the issue is closed, and the reply is finished then; a failed closing is finished in the
// same comment by the next run.
async function closeStale(github, request, thread, env, days) {
    const { comments } = thread;
    const repo = { owner: request.owner, repo: request.repo };
    const id = threadId(thread);
    const text = STALE_TEXT[staleLanguage(comments, env)];
    const reply = closed => `${text(days, closed)}\n\n${marker(id, closed ? 'stale' : 'stale-pending')}\n${SIGNATURE}`;
    const pending = triageComments(comments, env).find(comment => comment.body.includes(marker(id, 'stale-pending')));
    const { data: comment } = pending
        ? await github.rest.issues.updateComment({ ...repo, comment_id: pending.id, body: reply(false) })
        : await github.rest.issues.createComment({ ...request, body: reply(false) });
    await closeIssue(github, thread.issue, 'NOT_PLANNED', null);
    await github.rest.issues.updateComment({ ...repo, comment_id: comment.id, body: reply(true) });
}

// A reply to what the stale rule closed reopens it. Where triage takes the reply up (the bot
// alone answered, with rounds left, and the logs are there), triage reopens it itself; the
// rest (a thread the project answered, one at the round limit) is reopened here, for a person.
function reopenReason(thread, env) {
    const { issue, comments, timeline } = thread;
    if (!closedByBot(issue, env)) return 'the bot did not close it';
    const last = triageComments(comments, env)[0];
    if (!last || !isStaleComment(last)) return 'the stale rule did not close it';
    if (!projectAnswered(comments) && answers(comments, env).length < MAX_ROUNDS && hasLogs(issue, comments)) {
        return 'triage answers the reply';
    }
    const exempt = exemptReason(issue, comments, timeline, { projectThreads: true });
    if (exempt) return exempt;
    const closedAt = Date.parse(issue.closed_at || 0);
    if (!authorComments(issue, comments).some(comment => Date.parse(comment.created_at || 0) > closedAt)) {
        return 'its author has not replied';
    }
    return null;
}

// The stale rule, on sweeps: closes the open reports labelled triage:needs-info whose author
// has not answered for STALE_DAYS ("none" turns it off), and reopens those it closed whose
// author replied in a thread the project answered.
async function handleStale({ github, context, core, env = process.env, now = Date.now() }) {
    const days = staleDays(env);
    if (!days) {
        core.info('The stale rule is off.');
        return { closed: [], reopened: [] };
    }
    const hours = parsePositiveInt(env.SWEEP_HOURS, DEFAULT_SWEEP_HOURS, 'SWEEP_HOURS');
    const label = TRIAGE_LABELS.needs_info.name;
    const list = params => github.paginate(github.rest.issues.listForRepo, { ...context.repo, labels: label, per_page: 100, ...params });
    const closed = [];
    const reopened = [];
    const failures = [];
    for (const issue of await list({ state: 'open' })) {
        if (issue.pull_request) continue;
        const request = { ...context.repo, issue_number: issue.number };
        try {
            // The comments alone tell most that have not waited long enough: the label (in the
            // timeline) can only start the wait later than the last ask among them.
            const comments = await listComments(github, context.repo, issue.number);
            const lastAsk = Math.max(Date.parse(issue.created_at || 0),
                ...asks(comments, env).map(comment => Date.parse(comment.created_at || 0)));
            if (now - lastAsk < days * DAY) continue;
            const thread = await loadIssue(github, request, env);
            const reason = waitReason(thread, env, now, days);
            if (reason) {
                core.info(`Leaving issue #${issue.number} open: ${reason}.`);
                continue;
            }
            await closeStale(github, request, thread, env, days);
            core.info(`Closed issue #${issue.number}: it waited ${days} days for its author.`);
            closed.push(issue.number);
        } catch (error) {
            failures.push(`#${issue.number}: ${error.message}`);
        }
    }
    for (const issue of await list({ state: 'closed', since: new Date(now - hours * 3600 * 1000).toISOString() })) {
        if (issue.pull_request) continue;
        const request = { ...context.repo, issue_number: issue.number };
        try {
            const thread = await loadIssue(github, request, env);
            const reason = reopenReason(thread, env);
            if (reason) continue;
            await github.rest.issues.update({ ...request, state: 'open' });
            core.info(`Reopened issue #${issue.number}: its author replied.`);
            reopened.push(issue.number);
        } catch (error) {
            failures.push(`#${issue.number}: ${error.message}`);
        }
    }
    core.setOutput('stale_closed', JSON.stringify(closed));
    core.setOutput('stale_reopened', JSON.stringify(reopened));
    if (failures.length) throw new Error(`Could not handle ${failures.join('; ')}`);
    return { closed, reopened };
}

module.exports = {
    TRIAGE_LABELS, CLOSE_REASONS, inputId, marker, hasTriage, parseFields, attachments, skipReason, olderThan,
    sanitize, validateResult, decide, renderComment, discoverTriage, prepareTriage, publishTriage, markTriageError,
    handleLogs, handleStale,
};
