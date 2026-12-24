import assert from 'node:assert/strict';
import { describe, it } from 'node:test';

import { isWriteCommand } from './consoleEntries.ts';

describe('isWriteCommand', () => {
  it('recognises every command that can change data, in any case', () => {
    for (const line of [
      'SET a 1',
      'mset a 1 b 2',
      'Incr n',
      'DECR n',
      'delete a',
      'CLEAR',
      '  flushdb',
      'EXPIRE a 10',
      'persist a',
      'CLUSTER MIGRATE 0-99 abc',
      'cluster promote',
    ]) {
      assert.equal(isWriteCommand(line), true, line);
    }
  });

  it('treats read-only and session commands as reads', () => {
    for (const line of ['GET a', 'MGET a b', 'EXISTS a', 'TTL a', 'SIZE', 'DBSIZE', 'PING', 'INFO', 'COMMANDS', 'HELP', 'QUIT', 'EXIT', '']) {
      assert.equal(isWriteCommand(line), false, line);
    }
  });
});
