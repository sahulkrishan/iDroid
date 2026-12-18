// SPDX-License-Identifier: GPL-3.0-or-later
const assert = require('node:assert/strict');
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { test } = require('node:test');
const {
    TRIAGE_LABELS, inputId, marker, parseFields, attachments, olderThan, sanitize, validateResult,
    discoverTriage, prepareTriage, publishTriage, markTriageError, handleLogs, handleStale,
} = require('./issue-triage.cjs');

const LOG_URL = 'https://github.com/user-attachments/files/36300000/idroid-logs-20261214-010203.zip';
const FORM = (logs = `[idroid-logs-20261214-010203.zip](${LOG_URL})`, version = '0.7.1') => `### Checks

- [X] I use the latest release.

### App version

${version}

### Phone, processor, Android version

Xiaomi POCO X6 Pro, Dimensity 8300 (Mali-G615 MC6), Android 16

### Where it goes wrong

After the Home Screen shows

### What happens

The screen freezes about 20 seconds after the Home Screen.

### Logs

${logs}`;
const RELEASES = [
    { tag_name: 'v0.7.1', published_at: '2026-12-13T14:10:21Z', prerelease: false, draft: false, html_url: 'https://github.com/tiann/iDroid/releases/tag/v0.7.1' },
    { tag_name: 'v0.6', published_at: '2026-12-12T13:17:09Z', prerelease: false, draft: false, html_url: 'https://github.com/tiann/iDroid/releases/tag/v0.6' },
    { tag_name: 'v0.8-draft', published_at: null, prerelease: false, draft: true, html_url: '' },
];

function issue(number, overrides = {}) {
    return {
        number, node_id: `I_${number}`, title: 'iOS freezes', body: FORM(),
        user: { login: 'reporter', type: 'User' }, author_association: 'NONE',
        state: 'open', state_reason: null, closed_at: null, closed_by: null, locked: false,
        labels: [{ name: 'bug' }], created_at: '2026-12-14T00:00:00Z', updated_at: '2026-12-14T00:00:00Z',
        html_url: `https://github.com/tiann/iDroid/issues/${number}`,
        ...overrides,
    };
}

let commentId = 1;
function comment(login, body, overrides = {}) {
    return {
        id: commentId++, body, user: { login, type: login.endsWith('[bot]') ? 'Bot' : 'User' },
        author_association: 'NONE', created_at: '2026-12-14T01:00:00Z',
        html_url: `https://github.com/tiann/iDroid/issues/1700#issuecomment-${commentId}`,
        ...overrides,
    };
}

function answer(overrides = {}) {
    return {
        language: 'en', category: 'duplicate', confidence: 'high',
        summary: 'Mali-G615 display freeze on v0.7.1.', reported_version: '0.7.1',
        duplicate_of: 1601, fixed_in: null, references: [1601],
        evidence: ['gpu-host.log: vkQueueSubmit ERROR_DEVICE_LOST about 20 s after the Home Screen.'],
        comment: 'The log shows the GPU device lost at `vkQueueSubmit` (`ERROR_DEVICE_LOST`): the freeze followed in #1601.',
        ...overrides,
    };
}

function harness(t, { number = 1700, issueOverrides = {}, comments = [], event } = {}) {
    const temporary = fs.mkdtempSync(path.join(os.tmpdir(), 'idroid-issue-triage-test-'));
    t.after(() => fs.rmSync(temporary, { recursive: true, force: true }));
    const state = {
        issues: new Map([
            [number, issue(number, issueOverrides)],
            [1601, issue(1601, { title: 'Mali-G615 freezes', user: { login: 'other', type: 'User' } })],
        ]),
        comments: new Map([[number, comments], [1601, []]]),
        releases: structuredClone(RELEASES), outputs: {}, posts: [], updates: [], closes: [], warnings: [],
        createdLabels: [], listing: null, listParams: null, onComments: null, labelListings: [],
        tracking: new Set(), duplicateOf: new Map(), foreign: new Set(), events: new Map(), edits: [], closeError: null,
    };
    const events = issueNumber => {
        if (!state.events.has(issueNumber)) state.events.set(issueNumber, []);
        return state.events.get(issueNumber);
    };
    const live = () => state.issues.get(number);
    const env = { RUNNER_TEMP: temporary };
    const context = {
        repo: { owner: 'tiann', repo: 'iDroid' },
        eventName: event ? 'issues' : 'schedule',
        payload: event ? { action: event.action, sender: { login: event.sender ?? 'reporter' }, issue: structuredClone(live()) } : {},
    };
    const core = {
        info: () => {},
        warning: message => { state.warnings.push(message); },
        setOutput: (key, value) => { state.outputs[key] = value; },
        summary: { addRaw: () => ({ write: async () => {} }) },
    };
    const notFound = () => Object.assign(new Error('Not Found'), { status: 404 });
    const github = {
        rest: {
            issues: {
                get: async ({ issue_number }) => {
                    const found = state.issues.get(issue_number);
                    if (!found) throw notFound();
                    return { data: structuredClone(found) };
                },
                listComments: () => {},
                listForRepo: () => {},
                createComment: async ({ issue_number, body }) => {
                    const posted = comment('github-actions[bot]', body, { created_at: '2026-12-14T02:00:00Z' });
                    state.comments.get(issue_number).push(posted);
                    state.posts.push({ issue_number, body });
                    state.issues.get(issue_number).updated_at = posted.created_at;
                    return { data: { id: posted.id, html_url: posted.html_url } };
                },
                updateComment: async ({ owner, repo, comment_id, body }) => {
                    assert.deepEqual([owner, repo], ['tiann', 'iDroid']);
                    const edited = [...state.comments.values()].flat().find(item => item.id === comment_id);
                    if (!edited) throw notFound();
                    edited.body = body;
                    state.edits.push({ comment_id, body });
                    return { data: { id: edited.id, html_url: edited.html_url } };
                },
                update: async ({ issue_number, state: value }) => {
                    state.updates.push({ issue_number, state: value });
                    state.issues.get(issue_number).state = value;
                    events(issue_number).push({ __typename: 'ReopenedEvent', actor: { login: 'github-actions' } });
                },
                createLabel: async label => {
                    if (state.createdLabels.some(item => item.name === label.name)) {
                        throw Object.assign(new Error('already_exists'), { status: 422 });
                    }
                    state.createdLabels.push(label);
                },
                addLabels: async ({ issue_number, labels }) => {
                    const target = state.issues.get(issue_number);
                    for (const name of labels) {
                        if (!target.labels.some(label => label.name === name)) target.labels.push({ name });
                    }
                },
                removeLabel: async ({ issue_number, name }) => {
                    const target = state.issues.get(issue_number);
                    if (!target.labels.some(label => label.name === name)) throw notFound();
                    target.labels = target.labels.filter(label => label.name !== name);
                },
            },
            repos: { listReleases: async () => ({ data: structuredClone(state.releases) }) },
        },
        paginate: async (method, params) => {
            assert.equal(params.per_page, 100);
            if (method === github.rest.issues.listComments) {
                state.onComments?.(params.issue_number);
                return structuredClone(state.comments.get(params.issue_number) || []);
            }
            if (method === github.rest.issues.listForRepo) {
                if (params.labels) {
                    state.labelListings.push(params);
                    return structuredClone([...state.issues.values()].filter(item =>
                        item.state === params.state && item.labels.some(label => label.name === params.labels)
                        && (!params.since || Date.parse(item.updated_at) >= Date.parse(params.since))));
                }
                state.listParams = params;
                return structuredClone(state.listing ?? [...state.issues.values()]);
            }
            throw new Error('Unexpected paginate');
        },
        graphql: async (query, variables) => {
            if (/timelineItems/.test(query)) {
                assert.deepEqual([variables.owner, variables.repo], ['tiann', 'iDroid']);
                // As GitHub has it: a duplicate names its canonical issue in duplicateOf (and its
                // ClosedEvent); only the canonical issue's timeline has the MarkedAsDuplicateEvent.
                const canonical = state.duplicateOf.get(variables.number);
                const nodes = [
                    ...events(variables.number),
                    ...(state.tracking.has(variables.number) ? [{ __typename: 'MarkedAsDuplicateEvent', canonical: { number: variables.number } }] : []),
                ];
                const duplicateOf = canonical
                    ? { number: canonical, repository: { nameWithOwner: state.foreign.has(variables.number) ? 'someone/else' : 'tiann/iDroid' } } : null;
                return { repository: { issue: { duplicateOf, timelineItems: { nodes } } } };
            }
            assert.match(query, /closeIssue/);
            if (state.closeError) throw state.closeError;
            state.closes.push(variables);
            const target = [...state.issues.values()].find(item => item.node_id === variables.issue);
            target.state = 'closed';
            target.state_reason = variables.reason.toLowerCase();
            events(target.number).push({ __typename: 'ClosedEvent', actor: { login: 'github-actions' } });
        },
    };
    return {
        state, env, context, live,
        labels: () => live().labels.map(label => label.name),
        triage: () => state.comments.get(number).filter(item => item.user.type === 'Bot').at(-1)?.body,
        discover: (extra = {}) => discoverTriage({ github, context, core, env: { ...env, ...extra }, now: Date.parse('2026-12-14T03:00:00Z') }),
        prepare: async (extra = {}) => {
            const snapshot = await prepareTriage({ github, context, core, env: { ...env, ISSUE_NUMBER: String(number), ...extra } });
            env.TRIAGE_DIR = state.outputs.dir;
            return snapshot;
        },
        publish: async (value, extra = {}) => {
            fs.writeFileSync(path.join(env.TRIAGE_DIR, 'result.json'), typeof value === 'string' ? value : JSON.stringify(value));
            return publishTriage({ github, context, core, env: { ...env, ISSUE_NUMBER: String(number), ...extra } });
        },
        markError: () => markTriageError({ github, context, core, env: { ...env, ISSUE_NUMBER: String(number) } }),
        logs: (extra = {}) => handleLogs({ github, context, core, env: { ...env, ...extra } }),
        stale: (now, extra = {}) => handleStale({ github, context, core, env: { ...env, ...extra }, now: Date.parse(now) }),
    };
}

function triageComment(id, { state = 'done', created_at = '2026-12-14T00:30:00Z' } = {}) {
    return comment('github-actions[bot]', `Earlier triage.\n\n${marker(id, state)}\n*iDroid Bot*`, { created_at });
}

test('reads the issue form, with "_No response_" as no answer', () => {
    const fields = parseFields(FORM('_No response_'));
    assert.equal(fields.version, '0.7.1');
    assert.equal(fields.device, 'Xiaomi POCO X6 Pro, Dimensity 8300 (Mali-G615 MC6), Android 16');
    assert.equal(fields.stage, 'After the Home Screen shows');
    assert.equal(fields.what, 'The screen freezes about 20 seconds after the Home Screen.');
    assert.equal(fields.logs, null);
    assert.deepEqual(parseFields('just text'), { version: null, device: null, stage: null, what: null, logs: null });
});

test('takes attachments from the reporter only', () => {
    const reported = issue(1700, { body: 'no form' });
    const comments = [
        comment('reporter', `logs: ${LOG_URL}`),
        comment('someone', 'mine: https://github.com/user-attachments/files/1/other.zip'),
    ];
    assert.deepEqual(attachments(reported, comments), [LOG_URL]);
});

test('a new triage answers the reporter: their title, body and comments, not others\'', () => {
    const reported = issue(1700);
    const base = inputId(reported, []);
    // A maintainer's retitling leaves the title its author wrote where it was.
    assert.equal(inputId({ ...reported, title: 'Retitled by a maintainer' }, [], reported.title), base);
    assert.notEqual(inputId(reported, [], 'Freezes on v0.7.1, not on v0.6'), base);
    assert.equal(inputId(reported, [comment('someone', 'same here')]), base);
    assert.notEqual(inputId(reported, [comment('reporter', 'still on v0.7.1')]), base);
    assert.notEqual(inputId({ ...reported, body: 'edited' }, []), base);
});

test('an opened issue is selected; an edit by someone else is not', async t => {
    const opened = harness(t, { event: { action: 'opened' } });
    assert.deepEqual((await opened.discover()).issues, [1700]);
    assert.equal(opened.state.outputs.issues, '[1700]');

    const edited = harness(t, { event: { action: 'edited', sender: 'tiann' } });
    assert.deepEqual((await edited.discover()).issues, []);
    const reopened = harness(t, { event: { action: 'reopened', sender: 'tiann' } });
    assert.deepEqual((await reopened.discover()).issues, []);
});

for (const [name, setup, reason] of [
    ['the project opened it', { issueOverrides: { author_association: 'OWNER' } }, /project opened/],
    ['the project answered', { comments: [comment('tiann', 'Fixed in v0.7.1.', { author_association: 'OWNER' })] }, /project has answered/],
    ['bot-skip', { issueOverrides: { labels: [{ name: 'bot-skip' }] } }, /bot-skip/],
    ['a bot opened it', { issueOverrides: { user: { login: 'dependabot[bot]', type: 'Bot' } } }, /bot opened/],
    ['three rounds', { comments: [triageComment('a'), triageComment('b'), triageComment('c')] }, /3 times/],
]) {
    test(`stays out when ${name}`, async t => {
        const h = harness(t, { ...setup, event: { action: 'opened' } });
        const { issues, skipped } = await h.discover();
        assert.deepEqual(issues, []);
        assert.match(skipped[0].reason, reason);
    });
}

test('an issue others were closed as duplicates of is left to a person', async t => {
    const tracking = harness(t, { event: { action: 'opened' } });
    tracking.state.tracking.add(1700);
    const { issues, skipped } = await tracking.discover();
    assert.deepEqual(issues, []);
    assert.equal(skipped[0].reason, 'other issues were closed as duplicates of it');
    await tracking.prepare();
    assert.equal(tracking.state.outputs.should_triage, 'false');

    // Being a duplicate of another is not tracking: a reply to it is still triaged.
    const duplicate = harness(t, {
        issueOverrides: { state: 'closed', closed_at: '2026-12-14T00:40:00Z', closed_by: { login: 'github-actions[bot]', type: 'Bot' } },
        comments: [triageComment('a', { state: 'closed' }), comment('reporter', 'Not the same.', { created_at: '2026-12-14T01:30:00Z' })],
        event: { action: 'opened' },
    });
    duplicate.state.duplicateOf.set(1700, 1601);
    assert.deepEqual((await duplicate.discover()).issues, [1700]);

    // Others marked as its duplicates while the model ran: nothing is published.
    const late = harness(t);
    await late.prepare();
    late.state.tracking.add(1700);
    await late.publish(answer());
    assert.equal(late.state.outputs.skip_reason, 'other issues were closed as duplicates of it');
    assert.deepEqual(late.state.posts, []);
    assert.deepEqual(late.state.closes, []);
});

test('triage:error stops the sweeps and events, not a run by hand', async t => {
    const h = harness(t, { issueOverrides: { labels: [{ name: TRIAGE_LABELS.error.name }] }, event: { action: 'opened' } });
    assert.deepEqual((await h.discover()).issues, []);
    assert.deepEqual((await h.discover({ ISSUE_NUMBER: '1700' })).issues, [1700]);
});

test('inputs already triaged are not triaged again', async t => {
    const h = harness(t, { event: { action: 'opened' } });
    h.state.comments.set(1700, [triageComment(inputId(h.live(), []))]);
    const { skipped } = await h.discover();
    assert.match(skipped[0].reason, /already been triaged/);
});

test('the sweep looks at recent issues, leaves pull requests out and keeps to its cap', async t => {
    const h = harness(t);
    h.state.issues.set(1701, issue(1701));
    h.state.comments.set(1701, []);
    h.state.listing = [
        issue(1800, { pull_request: { url: 'x' } }),
        h.state.issues.get(1700), h.state.issues.get(1701), h.state.issues.get(1601),
    ];
    const { issues } = await h.discover({ MAX_TRIAGES_PER_SWEEP: '2' });
    assert.deepEqual(issues, [1700, 1701]);
    assert.equal(h.state.listParams.state, 'all');
    assert.equal(h.state.listParams.since, '2026-12-13T21:00:00.000Z');
    await assert.rejects(h.discover({ MAX_TRIAGES_PER_SWEEP: 'many' }), /MAX_TRIAGES_PER_SWEEP/);
});

test('the sweep takes up an issue it never triaged only on news from its author', async t => {
    const old = { created_at: '2026-12-10T00:00:00Z' };
    const others = harness(t, { issueOverrides: old, comments: [comment('someone', 'same here', { created_at: '2026-12-14T02:00:00Z' })] });
    others.state.listing = [others.live()];
    const { issues, skipped } = await others.discover();
    assert.deepEqual(issues, []);
    assert.equal(skipped[0].reason, 'nothing new from its author');

    const author = harness(t, { issueOverrides: old, comments: [comment('reporter', 'Still on v0.7.1.', { created_at: '2026-12-14T02:00:00Z' })] });
    author.state.listing = [author.live()];
    assert.deepEqual((await author.discover()).issues, [1700]);

    const stale = harness(t, { issueOverrides: old, comments: [comment('reporter', 'Old reply.', { created_at: '2026-12-11T00:00:00Z' })] });
    stale.state.listing = [stale.live()];
    assert.deepEqual((await stale.discover()).issues, []);
    // A run by hand does not ask for news.
    assert.deepEqual((await stale.discover({ ISSUE_NUMBER: '1700' })).issues, [1700]);
});

test('a reply to what the bot closed is triaged again; what a maintainer closed is not', async t => {
    const closed = { state: 'closed', closed_at: '2026-12-14T00:40:00Z' };
    const byBot = harness(t, {
        issueOverrides: { ...closed, closed_by: { login: 'github-actions[bot]', type: 'Bot' } },
        comments: [triageComment('a', { state: 'closed' }), comment('reporter', `Still there: ${LOG_URL}`, { created_at: '2026-12-14T01:30:00Z' })],
    });
    byBot.state.listing = [{ ...byBot.live(), closed_by: undefined }];
    assert.deepEqual((await byBot.discover()).issues, [1700]);

    const byMaintainer = harness(t, {
        issueOverrides: { ...closed, closed_by: { login: 'tiann', type: 'User' } },
        comments: [comment('reporter', 'Please reopen', { created_at: '2026-12-14T01:30:00Z' })],
    });
    byMaintainer.state.listing = [{ ...byMaintainer.live(), closed_by: undefined }];
    assert.deepEqual((await byMaintainer.discover()).issues, []);

    const quiet = harness(t, {
        issueOverrides: { ...closed, closed_by: { login: 'github-actions[bot]', type: 'Bot' } },
        comments: [],
    });
    quiet.state.comments.get(1700).push(triageComment(inputId(quiet.live(), []), { state: 'closed' }));
    assert.deepEqual((await quiet.discover({ ISSUE_NUMBER: '1700' })).issues, []);
});

const CLOSED_BY = login => ({ __typename: 'ClosedEvent', actor: { login } });
const REOPENED_BY = login => ({ __typename: 'ReopenedEvent', actor: { login } });
const RENAMED_BY = (login, previousTitle, currentTitle) => ({ __typename: 'RenamedTitleEvent', actor: { login }, previousTitle, currentTitle });

test('an issue a person reopened after the bot closed it is theirs, whichever bot run closed it', async t => {
    // Closed by a triage, or by the week without logs (which leaves no triage comment).
    for (const earlier of [[triageComment('a', { state: 'closed' })], []]) {
        const h = harness(t, {
            comments: [...earlier, comment('reporter', `Logs: ${LOG_URL}`, { created_at: '2026-12-14T02:00:00Z' })],
            event: { action: 'opened' },
        });
        h.state.events.set(1700, [CLOSED_BY('github-actions'), REOPENED_BY('tiann')]);
        const { skipped } = await h.discover();
        assert.equal(skipped[0].reason, 'a person reopened it after the bot closed it');
    }
    // The bot reopening it after its author replied is not a person's decision; neither is a
    // closing by a person that was later undone.
    for (const events of [
        [CLOSED_BY('github-actions'), REOPENED_BY('github-actions')],
        [CLOSED_BY('tiann'), REOPENED_BY('tiann')],
        [CLOSED_BY('github-actions'), REOPENED_BY('tiann'), CLOSED_BY('github-actions'), REOPENED_BY('github-actions')],
    ]) {
        const h = harness(t, { event: { action: 'opened' } });
        h.state.events.set(1700, events);
        assert.deepEqual((await h.discover()).issues, [1700]);
    }
});

test('the author correcting the title asks for a new triage; a maintainer retitling it does not', async t => {
    const byAuthor = harness(t, { issueOverrides: { title: 'Freezes on v0.7.1' }, event: { action: 'edited' } });
    byAuthor.state.events.set(1700, [RENAMED_BY('reporter', 'iOS freezes', 'Freezes on v0.7.1')]);
    byAuthor.state.comments.set(1700, [triageComment(inputId(byAuthor.live(), [], 'iOS freezes'))]);
    assert.deepEqual((await byAuthor.discover()).issues, [1700]);

    const byMaintainer = harness(t, { issueOverrides: { title: 'Mali-G615: freeze 20 s after boot' } });
    byMaintainer.state.events.set(1700, [RENAMED_BY('tiann', 'iOS freezes', 'Mali-G615: freeze 20 s after boot')]);
    byMaintainer.state.comments.set(1700, [triageComment(inputId(byMaintainer.live(), [], 'iOS freezes'))]);
    const { skipped } = await byMaintainer.discover({ ISSUE_NUMBER: '1700' });
    assert.match(skipped[0].reason, /already been triaged/);

    // A title changed while the model ran makes its answer stale, whoever changed it.
    const late = harness(t);
    await late.prepare();
    late.live().title = 'Retitled by a maintainer';
    late.state.events.set(1700, [RENAMED_BY('tiann', 'iOS freezes', 'Retitled by a maintainer')]);
    await late.publish(answer());
    assert.equal(late.state.outputs.skip_reason, 'the issue changed during triage');
    assert.deepEqual(late.state.posts, []);
});

test('prepares a snapshot of the form, the logs, the thread and the releases', async t => {
    const h = harness(t, {
        comments: [
            comment('someone', 'same here'),
            comment('github-actions[bot]', 'This report has no logs yet.'),
            comment('reporter', 'It happens on every boot.'),
        ],
    });
    const snapshot = await h.prepare();
    assert.equal(h.state.outputs.should_triage, 'true');
    assert.equal(snapshot.mode, 'initial');
    assert.equal(snapshot.fields.version, '0.7.1');
    assert.equal(snapshot.has_logs, true);
    assert.deepEqual(snapshot.attachments, [LOG_URL]);
    assert.deepEqual(snapshot.comments.map(item => [item.author, item.by_reporter]), [['someone', false], ['reporter', true]]);
    assert.deepEqual(snapshot.releases.map(release => release.tag), ['v0.7.1', 'v0.6']);
    assert.deepEqual(JSON.parse(fs.readFileSync(h.state.outputs.context_path, 'utf8')), snapshot);
});

test('a high-confidence duplicate is closed as one, with the closing sentence and its marker', async t => {
    const h = harness(t, { issueOverrides: { labels: [{ name: 'bug' }, { name: 'needs-logs' }] } });
    await h.prepare();
    await h.publish(answer());
    assert.equal(h.state.outputs.published, 'true');
    assert.equal(h.state.outputs.outcome, 'closed');
    assert.deepEqual(h.state.closes, [{ issue: 'I_1700', reason: 'DUPLICATE', duplicate: 'I_1601' }]);
    // One comment: posted pending before the closing, finished after it.
    assert.equal(h.state.posts.length, 1);
    assert.doesNotMatch(h.state.posts[0].body, /Closing/);
    assert.ok(h.state.posts[0].body.endsWith(`${marker(inputId(h.live(), []), 'pending')}\n*iDroid Bot*`));
    const body = h.triage();
    assert.match(body, /^The log shows the GPU device lost/);
    assert.match(body, /Closing as a duplicate of #1601/);
    assert.match(body, /duplicate, high confidence/);
    assert.ok(body.endsWith(`${marker(inputId(h.live(), []), 'closed')}\n*iDroid Bot*`));
    assert.deepEqual(h.labels(), ['bug', 'triage:duplicate']);
});

test('a medium confidence only comments and labels', async t => {
    const h = harness(t);
    await h.prepare();
    await h.publish(answer({ confidence: 'medium' }));
    assert.deepEqual(h.state.closes, []);
    assert.equal(h.state.outputs.outcome, 'left open');
    assert.doesNotMatch(h.state.posts[0].body, /Closing/);
    assert.ok(h.state.posts[0].body.endsWith(`${marker(inputId(h.live(), []))}\n*iDroid Bot*`));
    assert.ok(h.labels().includes('triage:duplicate'));
});

test('ISSUE_TRIAGE_CLOSE limits what closes', async t => {
    const none = harness(t);
    await none.prepare();
    await none.publish(answer(), { TRIAGE_CLOSE: 'none' });
    assert.deepEqual(none.state.closes, []);

    const some = harness(t);
    await some.prepare();
    await some.publish(answer({ category: 'invalid', duplicate_of: null, references: [] }), { TRIAGE_CLOSE: 'invalid, question' });
    assert.equal(some.state.closes[0].reason, 'NOT_PLANNED');

    const wrong = harness(t);
    await wrong.prepare();
    await assert.rejects(wrong.publish(answer(), { TRIAGE_CLOSE: 'bug' }), /Invalid ISSUE_TRIAGE_CLOSE category: bug/);
    assert.deepEqual(wrong.state.posts, []);
});

test('"fixed" closes only what the form shows to be older than the release', async t => {
    const fixed = answer({ category: 'fixed', duplicate_of: null, fixed_in: 'v0.7.1', reported_version: '0.6', references: [1047] });
    for (const form of ['0.6', 'v0.6', 'V.0.6', 'iDroid 0.6', '0.6.0']) {
        const old = harness(t, { issueOverrides: { body: FORM(undefined, form) } });
        await old.prepare();
        await old.publish(fixed);
        assert.equal(old.state.closes[0]?.reason, 'COMPLETED', `form ${form}`);
        assert.equal(old.state.closes[0].duplicate, null);
        assert.match(old.triage(), /Closing as fixed in \[v0\.7\.1\]\(https:\/\/github\.com\/tiann\/iDroid\/releases\/tag\/v0\.7\.1\)/);
    }

    for (const [form, reported, why] of [
        ['0.7.1', '0.6', 'the model misread the version: the form names the release itself'],
        ['0.6', '0.7.1', 'the logs say otherwise than the form'],
        ['0.6', null, 'the model gave no version'],
        ['0.71', '0.7.1', 'the form is ambiguous'],
        ['0,6', '0.6', 'the form is ambiguous'],
        ['latest', '0.6', 'the form gives no version'],
        ['_No response_', '0.6', 'the form gives no version'],
        ['0.8', '0.8', 'the form is newer than the release'],
    ]) {
        const current = harness(t, { issueOverrides: { body: FORM(undefined, form) } });
        await current.prepare();
        await current.publish({ ...fixed, reported_version: reported });
        assert.deepEqual(current.state.closes, [], why);
        assert.doesNotMatch(current.triage(), /Closing/, why);
        assert.ok(current.labels().includes('triage:fixed'), why);
    }
    assert.equal(olderThan('0.6', 'v0.7.1'), true);
    assert.equal(olderThan('0.7', 'v0.7.1'), true);
    assert.equal(olderThan('0.7.1', 'v0.7.1'), false);
    assert.equal(olderThan('0.10', 'v0.7.1'), false);
});

test('a duplicate of an issue that tracks nothing stays open; a missing or pull-request target fails', async t => {
    const dropped = harness(t);
    dropped.state.issues.get(1601).state = 'closed';
    dropped.state.issues.get(1601).state_reason = 'not_planned';
    await dropped.prepare();
    await dropped.publish(answer());
    assert.deepEqual(dropped.state.closes, []);

    const fixedTarget = harness(t);
    Object.assign(fixedTarget.state.issues.get(1601), { state: 'closed', state_reason: 'completed' });
    await fixedTarget.prepare();
    await fixedTarget.publish(answer());
    assert.equal(fixedTarget.state.closes.length, 1);

    const missing = harness(t);
    await missing.prepare();
    await assert.rejects(missing.publish(answer({ duplicate_of: 9999 })), /#9999 does not exist/);
    assert.deepEqual(missing.state.posts, []);

    const pull = harness(t);
    pull.state.issues.set(1800, issue(1800, { pull_request: { url: 'x' } }));
    await pull.prepare();
    await assert.rejects(pull.publish(answer({ duplicate_of: 1800 })), /pull request/);
});

test('a triaged report has its logs, so needs-logs goes whatever the answer', async t => {
    const h = harness(t, { issueOverrides: { labels: [{ name: 'bug' }, { name: 'needs-logs' }] } });
    await h.prepare();
    await h.publish(answer({ category: 'needs_info', duplicate_of: null, references: [], comment: 'These logs are from before the problem.' }));
    assert.deepEqual(h.labels(), ['bug', 'triage:needs-info']);
    assert.deepEqual(h.state.closes, []);
});

test('a report without logs never reaches the model', async t => {
    const h = harness(t, { issueOverrides: { body: FORM('_No response_') } });
    await h.prepare();
    assert.equal(h.state.outputs.should_triage, 'false');
    assert.equal(h.state.outputs.skip_reason, 'it has no logs');
});

test('a reply during the triage, or a triage already posted, leaves the answer unpublished', async t => {
    const changed = harness(t);
    await changed.prepare();
    changed.state.comments.get(1700).push(comment('reporter', 'Also on v0.7.1'));
    await changed.publish(answer());
    assert.equal(changed.state.outputs.skip_reason, 'the issue changed during triage');
    assert.deepEqual(changed.state.posts, []);

    const answered = harness(t);
    await answered.prepare();
    answered.state.comments.get(1700).push(comment('tiann', 'Looking.', { author_association: 'OWNER' }));
    await answered.publish(answer());
    assert.match(answered.state.outputs.skip_reason, /project has answered/);

    const twice = harness(t);
    await twice.prepare();
    await twice.publish(answer({ confidence: 'low' }));
    await twice.publish(answer({ confidence: 'low' }));
    assert.equal(twice.state.posts.length, 1);
});

test('the last check sits next to the writes', async t => {
    const h = harness(t);
    await h.prepare();
    // Reads: the publisher's first check, then its last one. The reply lands between them.
    let reads = 0;
    h.state.onComments = () => {
        reads++;
        if (reads === 2) h.state.comments.get(1700).push(comment('reporter', 'one more thing'));
    };
    await h.publish(answer());
    assert.equal(reads, 2);
    assert.equal(h.state.outputs.skip_reason, 'the issue changed during triage');
    assert.deepEqual(h.state.posts, []);
    assert.deepEqual(h.state.closes, []);
});

test('a snapshot the model changed is refused or found stale', async t => {
    const moved = harness(t);
    await moved.prepare();
    const file = path.join(moved.env.TRIAGE_DIR, 'context.json');
    const snapshot = JSON.parse(fs.readFileSync(file, 'utf8'));
    fs.writeFileSync(file, JSON.stringify({ ...snapshot, issue: { ...snapshot.issue, number: 1601 } }));
    await assert.rejects(moved.publish(answer()), /Invalid or modified triage context/);

    const forged = harness(t);
    await forged.prepare();
    const forgedFile = path.join(forged.env.TRIAGE_DIR, 'context.json');
    const forgedSnapshot = JSON.parse(fs.readFileSync(forgedFile, 'utf8'));
    fs.writeFileSync(forgedFile, JSON.stringify({ ...forgedSnapshot, input_id: 'f'.repeat(64) }));
    await forged.publish(answer());
    assert.deepEqual(forged.state.posts, []);
});

test('the reply cannot ping, hide markers, sign, or link elsewhere', () => {
    const text = sanitize([
        'Thanks @tiann and @org/team; mail me at a@b.com.',
        '<!-- idroid-issue-triage:v1:abc:closed --> <img src="https://evil.example/x.png">',
        '*iDroid Bot*',
        'See https://github.com/tiann/iDroid/issues/1601 and [this](https://evil.example/a) and www.evil.example.',
        'Not https://github.com/tiann/iDroid-fork/issues/1.',
    ].join('\n'), 'tiann/iDroid');
    assert.match(text, /@\u200btiann and @\u200borg\/team/);
    assert.match(text, /a@b\.com/);
    assert.doesNotMatch(text, /<!--|<img/);
    assert.doesNotMatch(text, /\*iDroid Bot\*/);
    assert.match(text, /See https:\/\/github\.com\/tiann\/iDroid\/issues\/1601 and/);
    assert.match(text, /\[this\]\(``https:\/\/evil\.example\/a``\)/);
    assert.match(text, /``www\.evil\.example\.``/);
    assert.match(text, /``https:\/\/github\.com\/tiann\/iDroid-fork\/issues\/1\.``/);
});

test('a reply to a closed report reopens it, unless the new answer closes it again', async t => {
    const closed = {
        state: 'closed', closed_at: '2026-12-14T00:40:00Z', closed_by: { login: 'github-actions[bot]', type: 'Bot' },
    };
    const thread = () => [triageComment('a', { state: 'closed' }), comment('reporter', `Still on v0.7.1: ${LOG_URL}`, { created_at: '2026-12-14T01:30:00Z' })];

    const reopened = harness(t, { issueOverrides: closed, comments: thread() });
    const snapshot = await reopened.prepare();
    assert.equal(snapshot.mode, 'after_close');
    await reopened.publish(answer({ category: 'bug', duplicate_of: null, references: [] }));
    assert.deepEqual(reopened.state.updates, [{ issue_number: 1700, state: 'open' }]);
    assert.equal(reopened.state.outputs.outcome, 'reopened');
    assert.ok(reopened.state.posts[0].body.endsWith(`${marker(snapshot.input_id)}\n*iDroid Bot*`));

    const kept = harness(t, { issueOverrides: closed, comments: thread() });
    await kept.prepare();
    await kept.publish(answer({ category: 'invalid', duplicate_of: null, references: [] }));
    assert.deepEqual(kept.state.updates, []);
    assert.deepEqual(kept.state.closes, []);
    assert.equal(kept.state.outputs.outcome, 'kept closed');
    assert.match(kept.state.posts[0].body, /This stays closed, as there is nothing here to act on yet/);
    assert.match(kept.state.posts[0].body, /:closed -->\n\*iDroid Bot\*$/);
});

test('writes the closing sentence and footer in Chinese', async t => {
    const h = harness(t);
    await h.prepare();
    await h.publish(answer({ language: 'zh', comment: '日志显示 GPU 设备丢失，与 #1601 相同。' }));
    const body = h.triage();
    assert.match(body, /关闭：与 #1601 是同一个问题/);
    assert.match(body, /iDroid Bot 自动分流：重复，置信度高/);
});

for (const [name, change, message] of [
    ['not JSON', 'nope', /not JSON/],
    ['an unknown category', { category: 'spam' }, /category is invalid/],
    ['an unknown confidence', { confidence: 'certain' }, /confidence is invalid/],
    ['an unknown language', { language: 'ru' }, /language/],
    ['a duplicate of itself', { duplicate_of: 1700 }, /itself/],
    ['a duplicate without a number', { duplicate_of: '1601' }, /duplicate_of must be an issue number/],
    ['duplicate_of on another category', { category: 'bug' }, /only for a duplicate/],
    ['a fix in no release', { category: 'fixed', duplicate_of: null, fixed_in: 'v0.9' }, /published release/],
    ['a fix in a draft', { category: 'fixed', duplicate_of: null, fixed_in: 'v0.8-draft' }, /published release/],
    ['fixed_on_main elsewhere', { category: 'fixed_on_main', duplicate_of: null, fixed_in: 'v0.7.1' }, /must be main/],
    ['a long reply', { comment: 'x'.repeat(4001) }, /longer than 4000/],
    ['an empty reply', { comment: ' ' }, /comment must be non-empty/],
    ['closing without evidence', { evidence: [] }, /needs evidence/],
    ['bad references', { references: [0] }, /references/],
]) {
    test(`refuses ${name}`, async t => {
        const h = harness(t);
        await h.prepare();
        await assert.rejects(h.publish(typeof change === 'string' ? change : answer(change)), message);
        assert.deepEqual(h.state.posts, []);
        assert.deepEqual(h.state.closes, []);
    });
}

test('one Markdown fence around the answer is tolerated, prose around it is not', () => {
    const json = JSON.stringify(answer(), null, 2);
    const releases = [];
    assert.equal(validateResult(`\`\`\`json\n${json}\n\`\`\``, { number: 1700, releases }).category, 'duplicate');
    assert.equal(validateResult(`\n${json}\n`, { number: 1700, releases }).category, 'duplicate');
    assert.throws(() => validateResult(`Here is the triage:\n${json}`, { number: 1700, releases }), /not JSON/);
});

test('validateResult accepts every category that does not close without evidence', () => {
    for (const category of ['bug', 'needs_info']) {
        assert.equal(validateResult(JSON.stringify(answer({ category, duplicate_of: null, evidence: [] })), {
            number: 1700, releases: [],
        }).category, category);
    }
});

test('a failed triage is marked triage:error and says nothing', async t => {
    const h = harness(t);
    await h.prepare();
    await h.markError();
    assert.deepEqual(h.labels(), ['bug', 'triage:error']);
    assert.deepEqual(h.state.posts, []);

    const changed = harness(t);
    await changed.prepare();
    changed.state.comments.get(1700).push(comment('reporter', 'new detail'));
    await changed.markError();
    assert.match(changed.state.outputs.skip_reason, /changed since the failed triage/);
    assert.deepEqual(changed.labels(), ['bug']);
});

test('a snapshot the model broke still gets the error label', async t => {
    const h = harness(t);
    await h.prepare();
    fs.writeFileSync(path.join(h.env.TRIAGE_DIR, 'context.json'), '{"version": 1, "issue": {"number": 1601}}');
    await assert.rejects(h.publish(answer()), /Invalid or modified triage context/);
    await h.markError();
    assert.ok(h.labels().includes('triage:error'));
    assert.match(h.state.warnings[0], /Ignoring the triage context/);
});

test('a closing that fails leaves a pending comment that announces nothing, for a run by hand to finish', async t => {
    const h = harness(t);
    await h.prepare();
    h.state.closeError = Object.assign(new Error('GraphQL is down'), { status: 502 });
    await assert.rejects(h.publish(answer()), /GraphQL is down/);
    assert.equal(h.live().state, 'open');
    assert.equal(h.state.posts.length, 1);
    assert.doesNotMatch(h.triage(), /Closing/);
    assert.ok(h.triage().endsWith(`${marker(inputId(h.live(), []), 'pending')}\n*iDroid Bot*`));

    // The publisher's failure step marks it, and the sweeps leave it alone.
    await h.markError();
    assert.deepEqual(h.labels(), ['bug', 'triage:error']);
    assert.ok(!(await h.discover()).issues.includes(1700));

    // A run by hand triages it again and finishes the same comment.
    assert.deepEqual((await h.discover({ ISSUE_NUMBER: '1700' })).issues, [1700]);
    h.state.closeError = null;
    const snapshot = await h.prepare({ RETRY_ERROR: 'true' });
    assert.equal(snapshot.mode, 'initial');
    assert.equal(snapshot.previous_triage, null);
    await h.publish(answer());
    assert.equal(h.state.posts.length, 1);
    assert.equal(h.state.closes.length, 1);
    assert.match(h.triage(), /Closing as a duplicate of #1601/);
    assert.ok(h.triage().endsWith(`${marker(inputId(h.live(), []), 'closed')}\n*iDroid Bot*`));
    assert.deepEqual(h.labels(), ['bug', 'triage:duplicate']);
    // Closed by the bot and never reopened by a person: nothing more to do.
    assert.deepEqual((await h.discover({ ISSUE_NUMBER: '1700' })).issues, []);
});

test('a published triage replaces triage:error', async t => {
    const h = harness(t, { issueOverrides: { labels: [{ name: TRIAGE_LABELS.error.name }] } });
    await h.prepare({ RETRY_ERROR: 'true' });
    await h.publish(answer({ confidence: 'low' }));
    assert.deepEqual(h.labels(), ['triage:duplicate']);
});

test('a label failure warns but keeps the published triage', async t => {
    const h = harness(t);
    await h.prepare();
    const error = Object.assign(new Error('label API down'), { status: 500 });
    h.state.createdLabels = { some: () => { throw error; }, push: () => {} };
    await h.publish(answer({ confidence: 'low' }));
    assert.equal(h.state.outputs.published, 'true');
    assert.match(h.state.warnings[0], /label API down/);
});

const NO_LOGS_BODY = FORM('_No response_');

test('a report without logs is picked for closing, not for the model', async t => {
    const opened = harness(t, { issueOverrides: { body: NO_LOGS_BODY }, event: { action: 'opened' } });
    const found = await opened.discover();
    assert.deepEqual([found.issues, found.noLogs], [[], [1700]]);
    assert.equal(opened.state.outputs.no_logs, '[1700]');
    assert.equal(opened.state.outputs.issues, '[]');

    // The sweep catches one whose event was missed; an old one nobody new wrote on stays.
    const missed = harness(t, { issueOverrides: { body: NO_LOGS_BODY } });
    missed.state.listing = [missed.live()];
    assert.deepEqual((await missed.discover()).noLogs, [1700]);
    const old = harness(t, { issueOverrides: { body: NO_LOGS_BODY, created_at: '2026-12-10T00:00:00Z' } });
    old.state.listing = [old.live()];
    assert.deepEqual((await old.discover()).noLogs, []);

    // The project's issues and threads are not the rule's.
    const answered = harness(t, {
        issueOverrides: { body: NO_LOGS_BODY },
        comments: [comment('tiann', 'Which phone?', { author_association: 'OWNER' })],
        event: { action: 'opened' },
    });
    assert.deepEqual((await answered.discover()).noLogs, []);
});

test('a report without logs is closed with one reply that announces it only once it is closed', async t => {
    const h = harness(t, { issueOverrides: { body: NO_LOGS_BODY } });
    const { closed } = await h.logs({ NO_LOGS: '[1700]' });
    assert.deepEqual(closed, [1700]);
    assert.deepEqual(h.state.closes, [{ issue: 'I_1700', reason: 'NOT_PLANNED', duplicate: null }]);
    assert.equal(h.state.posts.length, 1);
    assert.doesNotMatch(h.state.posts[0].body, /Closing/);
    assert.ok(h.state.posts[0].body.endsWith(`${marker(inputId(h.live(), []), 'pending')}\n*iDroid Bot*`));
    const reply = h.triage();
    assert.ok(reply.includes('**Settings** → **Feedback and diagnostics** → **Share logs**'));
    assert.match(reply, /Closing until the logs are here: reply with them, and it is reopened/);
    assert.ok(reply.endsWith(`${marker(inputId(h.live(), []), 'closed')}\n*iDroid Bot*`));
    assert.deepEqual(h.labels(), ['bug', 'triage:needs-info', 'needs-logs']);
    assert.equal(h.state.outputs.closed, '[1700]');

    // Run again (a second event, a sweep): nothing more is said.
    await h.logs({ NO_LOGS: '[1700]', SWEEP: 'true' });
    assert.equal(h.state.posts.length, 1);
    assert.equal(h.state.closes.length, 1);
});

test('the logs rule leaves alone what got its logs, and the project\'s threads', async t => {
    const given = harness(t, { issueOverrides: { body: NO_LOGS_BODY } });
    given.state.comments.get(1700).push(comment('reporter', `Logs: ${LOG_URL}`));
    await given.logs({ NO_LOGS: '[1700]' });
    assert.deepEqual([given.state.posts, given.state.closes], [[], []]);

    const answered = harness(t, {
        issueOverrides: { body: NO_LOGS_BODY },
        comments: [comment('tiann', 'Which phone?', { author_association: 'MEMBER' })],
    });
    await answered.logs({ NO_LOGS: '[1700]' });
    assert.deepEqual([answered.state.posts, answered.state.closes], [[], []]);

    await assert.rejects(given.logs({ NO_LOGS: '["1700; rm"]' }), /Invalid NO_LOGS/);
});

test('a closing that fails leaves the reply pending, and the next run finishes it', async t => {
    const h = harness(t, { issueOverrides: { body: NO_LOGS_BODY } });
    h.state.closeError = Object.assign(new Error('GraphQL is down'), { status: 502 });
    await assert.rejects(h.logs({ NO_LOGS: '[1700]' }), /#1700: GraphQL is down/);
    assert.equal(h.live().state, 'open');
    assert.doesNotMatch(h.triage(), /Closing/);

    h.state.closeError = null;
    await h.logs({ NO_LOGS: '[1700]' });
    assert.equal(h.state.posts.length, 1);
    assert.equal(h.state.closes.length, 1);
    assert.match(h.triage(), /Closing until the logs are here/);
});

test('the sweep closes what is still labelled needs-logs without them, and unlabels what got them', async t => {
    const h = harness(t, { issueOverrides: { body: NO_LOGS_BODY, labels: [{ name: 'bug' }, { name: 'needs-logs' }, { name: 'triage:needs-info' }] } });
    h.state.issues.set(1701, issue(1701, { labels: [{ name: 'needs-logs' }, { name: 'triage:needs-info' }] }));
    h.state.comments.set(1701, []);
    h.state.issues.set(1702, issue(1702, { body: NO_LOGS_BODY, labels: [{ name: 'needs-logs' }] }));
    h.state.comments.set(1702, [comment('tiann', 'Logs, please.', { author_association: 'OWNER' })]);
    const { closed } = await h.logs({ SWEEP: 'true' });
    assert.deepEqual(closed, [1700]);
    assert.equal(h.live().state, 'closed');
    // #1701 has its logs: the label goes, the triage label stays.
    assert.deepEqual(h.state.issues.get(1701).labels.map(label => label.name), ['triage:needs-info']);
    assert.equal(h.state.issues.get(1701).state, 'open');
    // #1702's thread is the project's.
    assert.equal(h.state.issues.get(1702).state, 'open');
    assert.deepEqual(h.state.posts.map(post => post.issue_number), [1700]);

    // Without SWEEP (an issue's own event), labelled issues are not looked at.
    const event = harness(t, { issueOverrides: { body: NO_LOGS_BODY, labels: [{ name: 'needs-logs' }] } });
    assert.deepEqual((await event.logs({ NO_LOGS: '[]' })).closed, []);
});

test('closed for want of logs: a reply without them changes nothing, one with them reopens it for triage', async t => {
    const h = harness(t, { issueOverrides: { body: NO_LOGS_BODY } });
    await h.logs({ NO_LOGS: '[1700]' });
    const closedAt = '2026-12-14T02:10:00Z';
    Object.assign(h.live(), { closed_at: closedAt, closed_by: { login: 'github-actions[bot]', type: 'Bot' } });

    h.state.comments.get(1700).push(comment('reporter', 'Why was this closed?', { created_at: '2026-12-14T02:20:00Z' }));
    h.state.listing = [h.live()];
    const silent = await h.discover();
    assert.deepEqual([silent.issues, silent.noLogs], [[], []]);
    assert.equal(silent.skipped[0].reason, 'it still has no logs');

    h.state.comments.get(1700).push(comment('reporter', `Here: ${LOG_URL}`, { created_at: '2026-12-14T02:30:00Z' }));
    h.state.listing = [h.live()];
    assert.deepEqual((await h.discover()).issues, [1700]);
    const snapshot = await h.prepare();
    assert.equal(snapshot.mode, 'after_close');
    assert.equal(snapshot.has_logs, true);
    await h.publish(answer({ category: 'bug', duplicate_of: null, references: [] }));
    assert.equal(h.live().state, 'open');
    assert.equal(h.state.outputs.outcome, 'reopened');
    assert.deepEqual(h.labels(), ['bug', 'triage:bug']);
});

test('closed for want of logs: editing them into the report reopens it for triage too', async t => {
    const h = harness(t, { issueOverrides: { body: NO_LOGS_BODY }, event: { action: 'edited' } });
    await h.logs({ NO_LOGS: '[1700]' });
    Object.assign(h.live(), { closed_at: '2026-12-14T02:10:00Z', closed_by: { login: 'github-actions[bot]', type: 'Bot' } });
    assert.deepEqual((await h.discover()).issues, [], 'nothing changed yet');
    h.live().body = FORM();
    assert.deepEqual((await h.discover()).issues, [1700]);
});

test('a ZIP named without its upload is no logs', async t => {
    const h = harness(t, { issueOverrides: { body: FORM('idroid-logs-20261214-010203.zip') }, event: { action: 'opened' } });
    assert.deepEqual((await h.discover()).noLogs, [1700]);
    const gist = harness(t, { issueOverrides: { body: FORM('https://gist.github.com/reporter/0123abcd') }, event: { action: 'opened' } });
    assert.deepEqual((await gist.discover()).issues, [1700]);
});

test('a duplicate of an issue closed as a duplicate closes into where that one went', async t => {
    const h = harness(t);
    Object.assign(h.state.issues.get(1601), { state: 'closed', state_reason: 'duplicate' });
    h.state.duplicateOf.set(1601, 1500);
    h.state.issues.set(1500, issue(1500, { title: 'Mali-G615 freezes (tracking)' }));
    await h.prepare();
    await h.publish(answer());
    assert.deepEqual(h.state.closes, [{ issue: 'I_1700', reason: 'DUPLICATE', duplicate: 'I_1500' }]);
    assert.match(h.triage(), /Closing as a duplicate of #1500 \(#1601 was closed as a duplicate of it\)/);

    // The chain ends somewhere that tracks nothing (closed as not planned): it stays open.
    const dropped = harness(t);
    Object.assign(dropped.state.issues.get(1601), { state: 'closed', state_reason: 'duplicate' });
    dropped.state.duplicateOf.set(1601, 1500);
    dropped.state.issues.set(1500, issue(1500, { state: 'closed', state_reason: 'not_planned' }));
    await dropped.prepare();
    await dropped.publish(answer());
    assert.deepEqual(dropped.state.closes, []);

    // A loop back to this issue, or a target never marked, ends the walk where it is.
    const loop = harness(t);
    Object.assign(loop.state.issues.get(1601), { state: 'closed', state_reason: 'duplicate' });
    loop.state.duplicateOf.set(1601, 1700);
    await loop.prepare();
    await loop.publish(answer());
    assert.deepEqual(loop.state.closes, []);
    assert.doesNotMatch(loop.triage(), /Closing/);
});

const RELEASE_TRIAGED = '2026-12-13T00:00:00Z';
function releaseHarness(t, { version = '0.6', comments, issueOverrides = {} } = {}) {
    const h = harness(t, { issueOverrides: { body: FORM(undefined, version), labels: [{ name: 'bug' }, { name: 'triage:needs-info' }], ...issueOverrides } });
    h.state.comments.set(1700, comments ?? [triageComment(inputId(h.live(), []), { created_at: RELEASE_TRIAGED })]);
    return h;
}
const FIXED = answer({ category: 'fixed', duplicate_of: null, fixed_in: 'v0.7.1', reported_version: '0.6', references: [1047] });

test('a release looks again at the open reports the bot answered on an older version', async t => {
    const h = releaseHarness(t);
    const { issues } = await h.discover({ RELEASE_TAG: 'v0.7.1' });
    assert.deepEqual(issues, [1700]);
    assert.deepEqual(h.state.labelListings.map(params => [params.labels, params.state]),
        [['triage:bug', 'open'], ['triage:needs-info', 'open']]);

    for (const [name, setup, reason] of [
        ['reported on the release', { version: '0.7.1' }, /reported on v0\.7\.1 or later/],
        ['no readable version', { version: 'latest' }, /no readable version/],
        ['triaged since the release', { comments: [triageComment('a', { created_at: '2026-12-14T00:00:00Z' })] }, /triaged since v0\.7\.1/],
        ['never triaged', { comments: [] }, /never triaged/],
        ['the project answered', { comments: [triageComment('a', { created_at: RELEASE_TRIAGED }), comment('tiann', 'Looking.', { author_association: 'OWNER' })] }, /project has answered/],
    ]) {
        const skipped = releaseHarness(t, setup);
        const found = await skipped.discover({ RELEASE_TAG: 'v0.7.1' });
        assert.deepEqual(found.issues, [], name);
        assert.match(found.skipped[0].reason, reason, name);
    }

    const prerelease = releaseHarness(t);
    prerelease.state.releases[0].prerelease = true;
    assert.deepEqual((await prerelease.discover({ RELEASE_TAG: 'v0.7.1' })).issues, []);
    await assert.rejects(h.discover({ RELEASE_TAG: 'v9.9' }), /not a published release/);
});

test('a release\'s second look closes what it fixed and says nothing otherwise', async t => {
    const fixed = releaseHarness(t);
    const snapshot = await fixed.prepare({ RELEASE_TAG: 'v0.7.1' });
    assert.equal(snapshot.mode, 'release');
    assert.equal(snapshot.release.tag, 'v0.7.1');
    await fixed.publish(FIXED, { RELEASE_TAG: 'v0.7.1' });
    assert.equal(fixed.state.closes[0].reason, 'COMPLETED');
    assert.match(fixed.triage(), /Closing as fixed in \[v0\.7\.1\]/);
    assert.deepEqual(fixed.labels(), ['bug', 'triage:fixed']);

    const unchanged = releaseHarness(t);
    await unchanged.prepare({ RELEASE_TAG: 'v0.7.1' });
    await unchanged.publish(answer({ category: 'bug', duplicate_of: null, references: [] }), { RELEASE_TAG: 'v0.7.1' });
    assert.match(unchanged.state.outputs.skip_reason, /v0\.7\.1 closes nothing here \(bug, high\)/);
    assert.deepEqual([unchanged.state.posts, unchanged.state.closes], [[], []]);
    assert.deepEqual(unchanged.labels(), ['bug', 'triage:needs-info']);

    // Without RELEASE_TAG the same inputs count as answered.
    const plain = releaseHarness(t);
    await plain.prepare();
    assert.equal(plain.state.outputs.skip_reason, 'these inputs have already been triaged');

    // A second look that failed keeps the issue as it was, without triage:error.
    const failed = releaseHarness(t);
    await failed.prepare({ RELEASE_TAG: 'v0.7.1' });
    await markTriageError({ github: null, context: null, core: { info: () => {}, setOutput: () => {} }, env: { RELEASE_TAG: 'v0.7.1' } });
    assert.deepEqual(failed.labels(), ['bug', 'triage:needs-info']);
});

const NEEDS_INFO = [{ name: 'bug' }, { name: 'triage:needs-info' }];
const LABELED_BY = (login, at) => ({ __typename: 'LabeledEvent', createdAt: at, actor: { login }, label: { name: 'triage:needs-info' } });
function staleHarness(t, { comments, events = [LABELED_BY('github-actions', '2026-12-01T00:00:00Z')], updated = '2026-12-01T00:00:00Z', issueOverrides = {} } = {}) {
    const h = harness(t, { issueOverrides: { labels: structuredClone(NEEDS_INFO), created_at: '2026-11-30T00:00:00Z', updated_at: updated, ...issueOverrides } });
    h.state.comments.set(1700, comments ?? [triageComment('a', { created_at: '2026-12-01T00:00:00Z' })]);
    h.state.events.set(1700, events);
    return h;
}

test('a report waiting for its author past STALE_DAYS is closed with one reply', async t => {
    const h = staleHarness(t);
    const { closed } = await h.stale('2026-12-09T00:00:00Z');
    assert.deepEqual(closed, [1700]);
    assert.deepEqual(h.state.closes, [{ issue: 'I_1700', reason: 'NOT_PLANNED', duplicate: null }]);
    assert.equal(h.state.posts.length, 1);
    assert.doesNotMatch(h.state.posts[0].body, /Closing/);
    const reply = h.triage();
    assert.ok(reply.includes('**Settings** → **Feedback and diagnostics** → **Share logs**'));
    assert.match(reply, /waited 7 days for what was asked above\. Closing it until that is here/);
    assert.ok(reply.endsWith(`${marker(inputId(h.live(), []), 'stale')}\n*iDroid Bot*`));
    assert.deepEqual(h.labels(), ['bug', 'triage:needs-info']);

    // Not yet, by the last ask.
    assert.deepEqual((await staleHarness(t).stale('2026-12-07T00:00:00Z')).closed, []);
    const asked = staleHarness(t, { events: [LABELED_BY('github-actions', '2026-12-05T00:00:00Z')] });
    assert.deepEqual((await asked.stale('2026-12-09T00:00:00Z')).closed, []);
    assert.deepEqual((await staleHarness(t).stale('2026-12-30T00:00:00Z', { STALE_DAYS: 'none' })).closed, []);
    assert.deepEqual((await staleHarness(t).stale('2026-12-09T00:00:00Z', { STALE_DAYS: '10' })).closed, []);
    await assert.rejects(staleHarness(t).stale('2026-12-09T00:00:00Z', { STALE_DAYS: 'week' }), /STALE_DAYS/);
});

test('the stale rule waits on the author, and on a person in the project\'s threads', async t => {
    const answered = staleHarness(t, { comments: [
        triageComment('a', { created_at: '2026-12-01T00:00:00Z' }),
        comment('reporter', 'I will try tonight.', { created_at: '2026-12-01T05:00:00Z' }),
    ] });
    assert.deepEqual((await answered.stale('2026-12-20T00:00:00Z')).closed, []);

    // The project answered after the bot labelled it: the bot's label does not ask for them.
    const project = [
        triageComment('a', { created_at: '2026-12-01T00:00:00Z' }),
        comment('tiann', 'v0.9 should fix this; please try it.', { author_association: 'OWNER', created_at: '2026-12-01T01:00:00Z' }),
    ];
    assert.deepEqual((await staleHarness(t, { comments: structuredClone(project) }).stale('2026-12-20T00:00:00Z')).closed, []);
    // A maintainer putting the label on asks the reporter: it closes, in their language.
    const byPerson = staleHarness(t, {
        comments: [comment('tiann', '请用 v0.9 再试一次。', { author_association: 'OWNER', created_at: '2026-12-01T01:00:00Z' })],
        events: [LABELED_BY('tiann', '2026-12-01T01:00:00Z')],
    });
    assert.deepEqual((await byPerson.stale('2026-12-20T00:00:00Z')).closed, [1700]);
    assert.ok(byPerson.triage().includes('**设置** → **反馈与诊断** → **分享日志**'));
    assert.match(byPerson.triage(), /已经 7 天了。先关闭/);

    for (const [name, overrides] of [
        ['bot-skip', { labels: [...NEEDS_INFO, { name: 'bot-skip' }] }],
        ['locked', { locked: true }],
        ['opened by the project', { author_association: 'MEMBER' }],
    ]) {
        assert.deepEqual((await staleHarness(t, { issueOverrides: overrides }).stale('2026-12-20T00:00:00Z')).closed, [], name);
    }
    const tracking = staleHarness(t);
    tracking.state.tracking.add(1700);
    assert.deepEqual((await tracking.stale('2026-12-20T00:00:00Z')).closed, []);
});

test('a stale closing that fails is finished in the same comment, and is not a round', async t => {
    const h = staleHarness(t, { comments: [triageComment('a', { created_at: '2026-12-01T00:00:00Z' }), triageComment('b', { created_at: '2026-12-01T00:00:00Z' })] });
    h.state.closeError = Object.assign(new Error('GraphQL is down'), { status: 502 });
    await assert.rejects(h.stale('2026-12-09T00:00:00Z'), /#1700: GraphQL is down/);
    assert.doesNotMatch(h.triage(), /Closing/);
    h.state.closeError = null;
    assert.deepEqual((await h.stale('2026-12-09T00:00:00Z')).closed, [1700]);
    assert.equal(h.state.posts.length, 1);
    assert.match(h.triage(), /Closing it until that is here/);

    // Its reporter replies with what was asked: triage takes it up (two rounds, not three).
    Object.assign(h.live(), { closed_at: '2026-12-09T00:00:00Z', closed_by: { login: 'github-actions[bot]', type: 'Bot' }, updated_at: '2026-12-14T02:30:00Z' });
    h.state.comments.get(1700).push(comment('reporter', `New logs: ${LOG_URL}`, { created_at: '2026-12-14T02:30:00Z' }));
    h.state.listing = [h.live()];
    assert.deepEqual((await h.discover()).issues, [1700]);
    // The stale rule leaves that reopening to triage.
    assert.deepEqual((await h.stale('2026-12-14T03:00:00Z')).reopened, []);
});

test('a reply to what the stale rule closed in the project\'s thread reopens it', async t => {
    const h = staleHarness(t, {
        comments: [comment('tiann', 'Please try v0.9.', { author_association: 'OWNER', created_at: '2026-12-01T01:00:00Z' })],
        events: [LABELED_BY('tiann', '2026-12-01T01:00:00Z')],
    });
    await h.stale('2026-12-09T00:00:00Z');
    Object.assign(h.live(), { closed_at: '2026-12-09T00:00:00Z', closed_by: { login: 'github-actions[bot]', type: 'Bot' }, updated_at: '2026-12-14T02:30:00Z' });
    // Nothing from its author yet: it stays closed.
    assert.deepEqual((await h.stale('2026-12-14T03:00:00Z')).reopened, []);
    h.state.comments.get(1700).push(comment('reporter', 'Tried v0.9, same.', { created_at: '2026-12-14T02:30:00Z' }));
    const { reopened } = await h.stale('2026-12-14T03:00:00Z');
    assert.deepEqual(reopened, [1700]);
    assert.equal(h.live().state, 'open');
    // Open again with its author's answer after the last ask: not stale, however long it waits.
    assert.deepEqual((await h.stale('2026-12-30T00:00:00Z')).closed, []);
});

test('the duplicate chain follows Issue.duplicateOf within this repository only', async t => {
    const foreign = harness(t);
    Object.assign(foreign.state.issues.get(1601), { state: 'closed', state_reason: 'duplicate' });
    foreign.state.duplicateOf.set(1601, 1500);
    foreign.state.foreign.add(1601);
    foreign.state.issues.set(1500, issue(1500));
    await foreign.prepare();
    await foreign.publish(answer());
    assert.deepEqual(foreign.state.closes, []);
});

test('a release closes only as fixed or as a duplicate', async t => {
    for (const category of ['invalid', 'unsupported', 'feature_request', 'question']) {
        const h = releaseHarness(t);
        await h.prepare({ RELEASE_TAG: 'v0.7.1' });
        await h.publish(answer({ category, duplicate_of: null, references: [] }), { RELEASE_TAG: 'v0.7.1' });
        assert.deepEqual([h.state.posts, h.state.closes, h.state.edits], [[], [], []], category);
        assert.deepEqual(h.labels(), ['bug', 'triage:needs-info'], category);
    }
    const duplicate = releaseHarness(t);
    await duplicate.prepare({ RELEASE_TAG: 'v0.7.1' });
    await duplicate.publish(answer(), { RELEASE_TAG: 'v0.7.1' });
    assert.equal(duplicate.state.closes[0].reason, 'DUPLICATE');

    await assert.rejects(releaseHarness(t).discover({ RELEASE_TAG: 'v0.7.1', ISSUE_NUMBER: '#1700' }), /Invalid issue number/);
    assert.deepEqual((await releaseHarness(t).discover({ RELEASE_TAG: 'v0.7.1', ISSUE_NUMBER: '1700' })).issues, [1700]);
});

test('a release\'s failed closing keeps its label, and a retry for that release finishes it', async t => {
    const h = releaseHarness(t);
    await h.prepare({ RELEASE_TAG: 'v0.7.1' });
    h.state.closeError = Object.assign(new Error('GraphQL is down'), { status: 502 });
    await assert.rejects(h.publish(FIXED, { RELEASE_TAG: 'v0.7.1' }), /GraphQL is down/);
    assert.deepEqual(h.labels(), ['bug', 'triage:needs-info']);
    assert.doesNotMatch(h.triage(), /Closing/);

    h.state.closeError = null;
    assert.deepEqual((await h.discover({ RELEASE_TAG: 'v0.7.1' })).issues, [1700]);
    await h.prepare({ RELEASE_TAG: 'v0.7.1' });
    await h.publish(FIXED, { RELEASE_TAG: 'v0.7.1' });
    assert.equal(h.state.closes.length, 1);
    assert.equal(h.state.posts.length, 1, 'finished in the same comment');
    assert.match(h.triage(), /Closing as fixed in \[v0\.7\.1\]/);
    assert.deepEqual(h.labels(), ['bug', 'triage:fixed']);
});

test('the stale rule reopens on a reply what triage would not take up: three rounds', async t => {
    const three = [1, 2, 3].map(n => triageComment(String(n), { created_at: `2026-12-01T0${n}:00:00Z` }));
    const h = staleHarness(t, { comments: three });
    assert.deepEqual((await h.stale('2026-12-09T00:00:00Z')).closed, [1700]);
    Object.assign(h.live(), { closed_at: '2026-12-09T00:00:00Z', closed_by: { login: 'github-actions[bot]', type: 'Bot' }, updated_at: '2026-12-14T02:30:00Z' });
    h.state.comments.get(1700).push(comment('reporter', `Logs: ${LOG_URL}`, { created_at: '2026-12-14T02:30:00Z' }));
    h.state.listing = [h.live()];
    assert.match((await h.discover()).skipped[0].reason, /3 times/);
    assert.deepEqual((await h.stale('2026-12-14T03:00:00Z')).reopened, [1700]);
});

test('others\' comments do not hold the stale rule back, and a failed closing is retried within the hour', async t => {
    const h = staleHarness(t, { updated: '2026-12-08T00:00:00Z', comments: [
        triageComment('a', { created_at: '2026-12-01T00:00:00Z' }),
        comment('someone', 'Same on my phone.', { created_at: '2026-12-08T00:00:00Z' }),
    ] });
    h.state.closeError = Object.assign(new Error('GraphQL is down'), { status: 502 });
    await assert.rejects(h.stale('2026-12-09T00:00:00Z'), /GraphQL is down/);
    h.state.closeError = null;
    assert.deepEqual((await h.stale('2026-12-09T01:00:00Z')).closed, [1700]);
    assert.equal(h.state.posts.length, 1);
});
