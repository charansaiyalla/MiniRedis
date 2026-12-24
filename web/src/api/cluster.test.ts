import assert from 'node:assert/strict';
import { describe, it } from 'node:test';

import { parseClusterResponse, shortId, slotsByOwner } from './cluster.ts';

const A = 'a'.repeat(40);
const B = 'b'.repeat(40);

function member(id: string, self: boolean) {
  return {
    id,
    self,
    state: 'healthy',
    role: 'primary',
    bus: '127.0.0.1:16381',
    clientHost: '127.0.0.1',
    respPort: 6381,
    tcpPort: 6380,
    httpPort: 8080,
    epoch: 0,
    group: id,
    primaryId: '',
    replOffset: 10,
    fenced: false,
    synced: false,
    mapVersion: 1,
    startedUnixMs: 1,
    lastHeardMsAgo: self ? 0 : 120,
    failures: 0,
    lastError: '',
  };
}

function sample() {
  return {
    enabled: true,
    name: 'miniredis',
    self: A,
    state: 'healthy',
    health: 'ok',
    problems: [],
    members: [member(A, true), member(B, false)],
    replication: {
      role: 'primary',
      epoch: 0,
      fenced: false,
      fenceReason: '',
      replId: 'f'.repeat(40),
      offset: 10,
      backlogFirstOffset: 1,
      backlogBytes: 500,
      minReplicas: 0,
      replicas: [],
      primaryAddress: '',
      primaryId: '',
      linkState: 'stopped',
      synced: false,
      primaryOffset: 0,
      lagRecords: 0,
      lagMs: -1,
      syncBytesDone: 0,
      syncBytesTotal: 0,
      fullSyncs: 0,
      partialSyncs: 0,
      lastError: '',
    },
    shards: {
      version: 2,
      hash: '779c9edb',
      slotsAssigned: 16384,
      slotCount: 16384,
      conflict: false,
      conflictDetail: '',
      ranges: [
        { first: 0, last: 8191, owner: A },
        { first: 8192, last: 16000, owner: B },
        { first: 16001, last: 16383, owner: A },
      ],
    },
    migrations: [],
    counters: { forwarded: 5, crossSlot: 1 },
  };
}

describe('cluster response', () => {
  it('accepts a disabled cluster', () => {
    assert.deepEqual(parseClusterResponse({ enabled: false }), { enabled: false });
  });

  it('accepts a full answer', () => {
    const parsed = parseClusterResponse(sample());
    assert.ok(parsed !== undefined && parsed.enabled);
    if (parsed?.enabled) {
      assert.equal(parsed.members.length, 2);
      assert.equal(parsed.shards.ranges.length, 3);
      assert.equal(parsed.counters.forwarded, 5);
    }
  });

  it('reads promotion coordination when the server sends it', () => {
    const answer = sample();
    const coordination = {
      coordinated: true,
      voters: 3,
      quorum: 2,
      voter: true,
      leaseMs: 3000,
      writeLease: 'valid',
      leaseMsLeft: 2500,
      leaseConfirmedBy: 3,
    };
    (answer.replication as Record<string, unknown>).coordination = coordination;
    const parsed = parseClusterResponse(answer);
    assert.ok(parsed?.enabled);
    if (parsed?.enabled) {
      assert.deepEqual(parsed.replication.coordination, coordination);
    }
    // Older servers send none; a malformed one is ignored, not fatal.
    const without = parseClusterResponse(sample());
    assert.ok(without?.enabled && without.replication.coordination === undefined);
    (answer.replication as Record<string, unknown>).coordination = { ...coordination, quorum: 'two' };
    const malformed = parseClusterResponse(answer);
    assert.ok(malformed?.enabled && malformed.replication.coordination === undefined);
  });

  it('rejects malformed answers', () => {
    assert.equal(parseClusterResponse(null), undefined);
    assert.equal(parseClusterResponse({ ...sample(), health: 'great' }), undefined);
    const badMember = sample();
    (badMember.members[1] as Record<string, unknown>).state = 'zombie';
    assert.equal(parseClusterResponse(badMember), undefined);
    const badRange = sample();
    (badRange.shards.ranges[0] as Record<string, unknown>).first = 'zero';
    assert.equal(parseClusterResponse(badRange), undefined);
  });

  it('sums slots per owner, largest first', () => {
    assert.deepEqual(slotsByOwner(sample().shards.ranges), [
      { owner: A, slots: 8192 + 383 },
      { owner: B, slots: 7809 },
    ]);
    assert.equal(shortId(B), 'bbbbbbbb');
  });
});
