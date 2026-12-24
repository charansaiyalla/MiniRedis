import assert from 'node:assert/strict';
import { describe, it } from 'node:test';

import { addToHistory, HISTORY_LIMIT, recallStep } from './history.ts';
import { filterToPattern } from './keys.ts';
import { loadPollInterval, savePollInterval } from './preferences.ts';
import { applyCompletion, canWrite, COMMANDS, completions, isAdmin, roleAllows, usageHint } from './commands.ts';

describe('autocomplete', () => {
  it('completes command names case-insensitively', () => {
    assert.deepEqual(
      completions('ex').map((command) => command.name),
      ['EXISTS', 'EXPIRE', 'EXIT'],
    );
    assert.deepEqual(
      completions('  P').map((command) => command.name),
      ['PERSIST', 'PING'],
    );
    assert.deepEqual(completions(''), []);
    assert.deepEqual(
      completions('cl').map((command) => command.name),
      ['CLEAR', 'CLUSTER'],
    );
    assert.deepEqual(completions('GET'), []); // complete already
    assert.deepEqual(completions('SET a'), []); // past the first word
    assert.deepEqual(completions('xyz'), []);
    assert.equal(applyCompletion('EXPIRE'), 'EXPIRE ');
  });

  it('shows the usage of the command being typed', () => {
    assert.equal(usageHint('set user 1')?.usage, 'SET key value [EX seconds]');
    assert.equal(usageHint('nothing'), undefined);
  });

  it('lists every command once', () => {
    assert.equal(new Set(COMMANDS.map((command) => command.name)).size, COMMANDS.length);
    assert.equal(COMMANDS.length, 22);
  });
});

describe('roles', () => {
  it('matches the server rules', () => {
    assert.equal(roleAllows('readonly', 'read'), true);
    assert.equal(roleAllows('readonly', 'write'), false);
    assert.equal(roleAllows('readwrite', 'write'), true);
    assert.equal(roleAllows('readwrite', 'admin'), false);
    assert.equal(roleAllows('admin', 'admin'), true);
    assert.equal(roleAllows('readonly', 'public'), true);
    // Authentication off: everything.
    assert.equal(canWrite(null), true);
    assert.equal(isAdmin(null), true);
    assert.equal(isAdmin('readwrite'), false);
  });
});

describe('history', () => {
  it('skips repeats and keeps a bounded list', () => {
    let history: string[] = [];
    history = addToHistory(history, 'GET a');
    history = addToHistory(history, 'GET a');
    history = addToHistory(history, '  ');
    assert.deepEqual(history, ['GET a']);
    for (let i = 0; i < HISTORY_LIMIT + 10; i += 1) history = addToHistory(history, `GET ${i}`);
    assert.equal(history.length, HISTORY_LIMIT);
    assert.equal(history[history.length - 1], `GET ${HISTORY_LIMIT + 9}`);
  });

  it('steps up and down through the history', () => {
    const history = ['one', 'two', 'three'];
    let state = recallStep(history, undefined, 'up');
    assert.deepEqual(state, { index: 2, line: 'three' });
    state = recallStep(history, state.index, 'up');
    state = recallStep(history, state.index, 'up');
    state = recallStep(history, state.index, 'up'); // stays at the oldest
    assert.deepEqual(state, { index: 0, line: 'one' });
    state = recallStep(history, state.index, 'down');
    assert.deepEqual(state, { index: 1, line: 'two' });
    assert.deepEqual(recallStep(history, 2, 'down'), { index: undefined, line: '' });
    assert.deepEqual(recallStep([], undefined, 'up'), { index: undefined, line: '' });
  });
});

describe('key filter', () => {
  it('turns text into a substring pattern and keeps globs', () => {
    assert.equal(filterToPattern(''), '');
    assert.equal(filterToPattern(' user '), '*user*');
    assert.equal(filterToPattern('user:*'), 'user:*');
    assert.equal(filterToPattern('a\\b'), '*a\\\\b*');
  });
});

describe('preferences', () => {
  it('stores only an allowed refresh interval', () => {
    const values = new Map<string, string>();
    const store = {
      getItem: (key: string) => values.get(key) ?? null,
      setItem: (key: string, value: string) => void values.set(key, value),
    };
    assert.equal(loadPollInterval(store), 5000);
    savePollInterval(10_000, store);
    assert.equal(loadPollInterval(store), 10_000);
    values.set('miniredis.pollIntervalMs', '1');
    assert.equal(loadPollInterval(store), 5000);
    assert.equal(loadPollInterval(undefined), 5000);
  });
});
