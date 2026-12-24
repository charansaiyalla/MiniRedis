import { type FormEvent, useCallback, useEffect, useState } from 'react';

import {
  type ClusterMember,
  type ClusterStatus,
  type NodeStateName,
  shortId,
  slotsByOwner,
} from '../api/cluster.ts';
import type { ApiClient } from '../api/client.ts';
import { usePolling } from '../hooks/usePolling.ts';
import { formatBytes, formatCount } from '../lib/format.ts';
import { Freshness } from './Freshness.tsx';
import { DisconnectedNotice, RequestErrorNotice } from './Notice.tsx';
import { StatCard } from './StatCard.tsx';

interface ClusterProps {
  client: ApiClient;
  connected: boolean;
  intervalMs: number;
  paused: boolean;
  isAdmin: boolean;
  onDataChanged: () => void;
  onRequestFailed: () => void;
}

// Health classes shared with the Server Info page.
function stateClass(state: NodeStateName | 'ok' | 'degraded' | 'fail'): string {
  switch (state) {
    case 'ok':
    case 'healthy':
      return 'health health--ok';
    case 'fail':
    case 'unreachable':
    case 'stopped':
      return 'health health--down';
    default:
      return 'health health--degraded';
  }
}

function ago(ms: number): string {
  if (ms < 0) return 'never';
  if (ms < 1000) return `${ms} ms ago`;
  if (ms < 60_000) return `${(ms / 1000).toFixed(1)} s ago`;
  return `${Math.round(ms / 60_000)} min ago`;
}

function clientAddress(member: ClusterMember): string {
  if (member.respPort === 0) return '-';
  return `${member.clientHost}:${member.respPort}`;
}

export function Cluster({ client, connected, intervalMs, paused, isAdmin, onDataChanged, onRequestFailed }: ClusterProps) {
  const fetchCluster = useCallback(() => client.cluster(), [client]);
  const polled = usePolling(fetchCluster, { enabled: connected, intervalMs, paused, onError: onRequestFailed });
  const data = polled.data;

  return (
    <div className="page">
      <div className="page__head">
        <div>
          <h2 className="page__title">Cluster</h2>
          <p className="page__subtitle">
            Nodes, replication and hash slots as this node sees them. Node states are suspicions from missed heartbeats, not
            proof of failure.
          </p>
        </div>
        <Freshness
          updatedAt={polled.updatedAt}
          stale={polled.stale}
          paused={paused}
          loading={polled.loading}
          onRefresh={polled.reload}
          disabled={!connected}
        />
      </div>

      {!connected && <DisconnectedNotice apiUrl={client.baseUrl} />}
      {connected && polled.error !== undefined && <RequestErrorNotice detail={polled.error} hasData={data !== undefined} />}
      {connected && data === undefined && polled.error === undefined && <p className="muted">Loading…</p>}

      {data !== undefined && !data.enabled && (
        <section className="card">
          <h3 className="card__title">Clustering is off</h3>
          <p className="muted">
            This server runs as a single node. Start it with <code>MINIREDIS_CLUSTER=on</code>, a shared{' '}
            <code>MINIREDIS_CLUSTER_SECRET</code> and <code>MINIREDIS_CLUSTER_PEERS</code> to join a cluster (see
            docs/cluster.md).
          </p>
        </section>
      )}

      {data !== undefined && data.enabled && (
        <ClusterView status={data} client={client} isAdmin={isAdmin} stale={polled.stale || !connected} onChanged={() => {
          polled.reload();
          onDataChanged();
        }} />
      )}
    </div>
  );
}

function ClusterView({
  status,
  client,
  isAdmin,
  stale,
  onChanged,
}: {
  status: ClusterStatus;
  client: ApiClient;
  isAdmin: boolean;
  stale: boolean;
  onChanged: () => void;
}) {
  const others = status.members.filter((member) => !member.self);
  const healthy = status.members.filter((member) => member.state === 'healthy').length;
  const self = status.members.find((member) => member.self);
  const replication = status.replication;
  const shards = status.shards;
  const owners = slotsByOwner(shards.ranges);
  const nameOf = (id: string) => {
    const member = status.members.find((m) => m.id === id);
    return member === undefined ? shortId(id) : `${shortId(id)}${member.self ? ' (this node)' : ''}`;
  };

  return (
    <>
      <div className="stat-grid">
        <StatCard
          label="Cluster state"
          value={status.health}
          emphasis={status.health !== 'ok'}
          note={status.problems.length === 0 ? `Cluster "${status.name}"` : `${status.problems.length} problem(s) below`}
        />
        <StatCard
          label="Nodes"
          value={`${healthy} / ${status.members.length}`}
          note={`healthy, as seen from ${shortId(status.self)} (this node counts as healthy)`}
        />
        <StatCard
          label="This node"
          value={replication.role}
          {...(replication.fenced ? { badge: 'Fenced' } : {})}
          note={`Epoch ${replication.epoch}; ${self === undefined ? '' : self.bus}`}
        />
        <StatCard
          label="Hash slots"
          value={shards.version === 0 ? 'Not sharded' : `${formatCount(shards.slotsAssigned)} / ${formatCount(shards.slotCount)}`}
          note={shards.version === 0 ? 'Every node holds its own data' : `Shard map version ${shards.version}`}
        />
      </div>

      {status.problems.length > 0 && (
        <div className="notice notice--error" role="status">
          <p className="notice__title">Problems</p>
          <ul className="notice__body">
            {status.problems.map((problem) => (
              <li key={problem}>{problem}</li>
            ))}
          </ul>
        </div>
      )}

      <section className="card">
        <h3 className="card__title">Nodes</h3>
        <div className="table-scroll">
          <table className="kv">
            <thead>
              <tr>
                <th scope="col">Node</th>
                <th scope="col">State</th>
                <th scope="col">Role</th>
                <th scope="col">Cluster bus</th>
                <th scope="col">Clients (RESP)</th>
                <th scope="col" className="kv__num">Epoch</th>
                <th scope="col" className="kv__num">Offset</th>
                <th scope="col">Last heard</th>
              </tr>
            </thead>
            <tbody>
              {status.members.map((member) => (
                <tr key={member.id} title={member.lastError === '' ? member.id : `${member.id}\nLast error: ${member.lastError}`}>
                  <td>
                    <code>{shortId(member.id)}</code>
                    {member.self && <span className="badge">this node</span>}
                    {member.fenced && <span className="badge">fenced</span>}
                  </td>
                  <td>
                    <span className={stateClass(member.state)}>{member.state}</span>
                  </td>
                  <td>
                    {member.role}
                    {member.role === 'replica' && member.primaryId !== '' && (
                      <span className="muted small"> of {shortId(member.primaryId)}{member.synced ? ', in sync' : ', not in sync'}</span>
                    )}
                  </td>
                  <td>
                    <code>{member.bus}</code>
                  </td>
                  <td>
                    <code>{clientAddress(member)}</code>
                  </td>
                  <td className="kv__num">{member.epoch}</td>
                  <td className="kv__num">{formatCount(member.replOffset)}</td>
                  <td className="muted small">
                    {member.self ? 'now' : ago(member.lastHeardMsAgo)}
                    {member.failures > 0 && ` (${member.failures} failed)`}
                  </td>
                </tr>
              ))}
            </tbody>
          </table>
        </div>
      </section>

      <section className="card">
        <h3 className="card__title">Replication</h3>
        {replication.role === 'primary' ? (
          <>
            <dl className="facts">
              <dt>History</dt>
              <dd>
                <code>{replication.replId}</code> at offset {formatCount(replication.offset)}
              </dd>
              <dt>Backlog</dt>
              <dd>
                {formatBytes(replication.backlogBytes)} in memory, from offset {formatCount(replication.backlogFirstOffset)}
              </dd>
              <dt>Write acknowledgements</dt>
              <dd>
                {replication.minReplicas === 0
                  ? 'none required: a write succeeds once applied here (replication is asynchronous)'
                  : `${replication.minReplicas} replica(s) must acknowledge each write`}
              </dd>
              {replication.fenced && (
                <>
                  <dt>Fenced</dt>
                  <dd>{replication.fenceReason}</dd>
                </>
              )}
              {replication.coordination?.coordinated && (
                <>
                  <dt>Write lease</dt>
                  <dd>
                    {replication.coordination.writeLease === 'valid'
                      ? `held: ${replication.coordination.leaseConfirmedBy} of ${replication.coordination.voters} voters confirmed it (${replication.coordination.quorum} needed)`
                      : replication.coordination.writeLease === 'superseded'
                        ? 'lost: the voters promised a newer epoch to another node; writes are refused'
                        : `not held: ${replication.coordination.leaseConfirmedBy} of ${replication.coordination.voters} voters confirmed it, ${replication.coordination.quorum} needed; writes are refused`}
                  </dd>
                </>
              )}
            </dl>
            {replication.replicas.length === 0 ? (
              <p className="muted small">No replica has connected to this primary.</p>
            ) : (
              <table className="kv">
                <thead>
                  <tr>
                    <th scope="col">Replica</th>
                    <th scope="col">State</th>
                    <th scope="col" className="kv__num">Acknowledged</th>
                    <th scope="col" className="kv__num">Lag (records)</th>
                    <th scope="col">Last request</th>
                  </tr>
                </thead>
                <tbody>
                  {replication.replicas.map((replica) => (
                    <tr key={replica.id}>
                      <td>
                        <code>{shortId(replica.id)}</code> <span className="muted small">{replica.address}</span>
                      </td>
                      <td>
                        <span className={replica.online ? 'health health--ok' : 'health health--degraded'}>
                          {replica.fullSync ? 'full sync' : replica.online ? 'online' : 'offline'}
                        </span>
                      </td>
                      <td className="kv__num">{formatCount(replica.ackedOffset)}</td>
                      <td className="kv__num">{formatCount(replica.lagRecords)}</td>
                      <td className="muted small">{ago(replica.lastSeenMsAgo)}</td>
                    </tr>
                  ))}
                </tbody>
              </table>
            )}
          </>
        ) : (
          <dl className="facts">
            <dt>Primary</dt>
            <dd>
              <code>{replication.primaryAddress || '-'}</code>
              {replication.primaryId !== '' && <span className="muted small"> ({shortId(replication.primaryId)})</span>}
            </dd>
            <dt>Link</dt>
            <dd>
              <span className={replication.synced ? 'health health--ok' : 'health health--degraded'}>
                {replication.linkState}
              </span>{' '}
              {replication.synced ? 'in sync' : 'not in sync'}
              {replication.lastError !== '' && <span className="muted small"> — {replication.lastError}</span>}
            </dd>
            <dt>Position</dt>
            <dd>
              offset {formatCount(replication.offset)} of {formatCount(replication.primaryOffset)} (
              {formatCount(replication.lagRecords)} records behind
              {replication.lagMs >= 0 ? `, last caught up ${ago(replication.lagMs)}` : ''})
            </dd>
            {replication.linkState === 'full-sync' && replication.syncBytesTotal > 0 && (
              <>
                <dt>Full sync</dt>
                <dd>
                  {formatBytes(replication.syncBytesDone)} of {formatBytes(replication.syncBytesTotal)}
                </dd>
              </>
            )}
            <dt>Synchronisations</dt>
            <dd>
              {replication.fullSyncs} full, {replication.partialSyncs} partial
            </dd>
          </dl>
        )}
      </section>

      <section className="card">
        <h3 className="card__title">Hash slots</h3>
        {shards.version === 0 ? (
          <p className="muted small">
            No shard map: keys are not routed between nodes. An administrator assigns the {formatCount(shards.slotCount)} slots
            with CLUSTER SETUP.
          </p>
        ) : (
          <>
            {shards.conflict && <p className="form-error">Shard map conflict: {shards.conflictDetail}</p>}
            <p className="muted small">
              Version {shards.version}, content hash <code>{shards.hash}</code>. A key&apos;s slot is CRC16 of the key (or of its{' '}
              {'{hash tag}'}) modulo {formatCount(shards.slotCount)}.
            </p>
            <table className="kv">
              <thead>
                <tr>
                  <th scope="col">Owner</th>
                  <th scope="col">Slot ranges</th>
                  <th scope="col" className="kv__num">Slots</th>
                  <th scope="col">Share</th>
                </tr>
              </thead>
              <tbody>
                {owners.map(({ owner, slots }) => (
                  <tr key={owner}>
                    <td>
                      <code>{nameOf(owner)}</code>
                    </td>
                    <td className="small">
                      <code>
                        {shards.ranges
                          .filter((range) => range.owner === owner)
                          .map((range) => (range.first === range.last ? `${range.first}` : `${range.first}-${range.last}`))
                          .join(', ')}
                      </code>
                    </td>
                    <td className="kv__num">{formatCount(slots)}</td>
                    <td>
                      <div className="share" role="img" aria-label={`${((100 * slots) / shards.slotCount).toFixed(1)}% of the slots`}>
                        <div className="share__fill" style={{ width: `${(100 * slots) / shards.slotCount}%` }} />
                      </div>
                      <span className="muted small">{((100 * slots) / shards.slotCount).toFixed(1)}%</span>
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
          </>
        )}
      </section>

      <section className="card">
        <h3 className="card__title">Slot migrations</h3>
        {status.migrations.length === 0 ? (
          <p className="muted small">No migration has run on this node since it started.</p>
        ) : (
          <table className="kv">
            <thead>
              <tr>
                <th scope="col">Migration</th>
                <th scope="col">Slots</th>
                <th scope="col">From → to</th>
                <th scope="col">Phase</th>
                <th scope="col" className="kv__num">Keys</th>
                <th scope="col" className="kv__num">Bytes</th>
              </tr>
            </thead>
            <tbody>
              {[...status.migrations].reverse().map((migration) => (
                <tr key={migration.id} title={migration.error}>
                  <td>
                    <code>{migration.id}</code>
                  </td>
                  <td>
                    <code>{migration.ranges}</code>
                  </td>
                  <td>
                    {nameOf(migration.source)} → {nameOf(migration.target)}
                  </td>
                  <td>
                    <span
                      className={
                        migration.phase === 'done'
                          ? 'health health--ok'
                          : migration.phase === 'failed'
                            ? 'health health--down'
                            : 'health health--degraded'
                      }
                    >
                      {migration.phase}
                    </span>
                    {migration.error !== '' && <span className="muted small"> {migration.error}</span>}
                  </td>
                  <td className="kv__num">
                    {formatCount(migration.keysCopied)} / {formatCount(migration.keysTotal)}
                  </td>
                  <td className="kv__num">{formatBytes(migration.bytesCopied)}</td>
                </tr>
              ))}
            </tbody>
          </table>
        )}
      </section>

      <section className="card">
        <h3 className="card__title">Routing and traffic</h3>
        <dl className="facts">
          <dt>Forwarded commands</dt>
          <dd>
            {formatCount(status.counters.forwarded ?? 0)} ({formatCount(status.counters.forwardFailures ?? 0)} could not reach
            the owner)
          </dd>
          <dt>Refused by routing</dt>
          <dd>
            {formatCount(status.counters.crossSlot ?? 0)} CROSSSLOT, {formatCount(status.counters.staleRoutes ?? 0)} stale map,{' '}
            {formatCount(status.counters.routingErrors ?? 0)} other
          </dd>
          <dt>Heartbeats</dt>
          <dd>
            {formatCount(status.counters.heartbeatsSent ?? 0)} sent, {formatCount(status.counters.heartbeatFailures ?? 0)} failed
          </dd>
          <dt>Cluster bus</dt>
          <dd>
            {formatCount(status.counters.busAuthFailures ?? 0)} authentication failures,{' '}
            {formatCount(status.counters.busProtocolErrors ?? 0)} malformed messages
          </dd>
        </dl>
      </section>

      {isAdmin && <ClusterAdmin status={status} others={others} client={client} stale={stale} onChanged={onChanged} />}
    </>
  );
}

function ClusterAdmin({
  status,
  others,
  client,
  stale,
  onChanged,
}: {
  status: ClusterStatus;
  others: ClusterMember[];
  client: ApiClient;
  // The status shown is old (the server stopped answering, or the last
  // request failed): actions are disabled until it is current again.
  stale: boolean;
  onChanged: () => void;
}) {
  const [busy, setBusy] = useState(false);
  const [result, setResult] = useState<{ ok: boolean; text: string } | undefined>();
  const [ranges, setRanges] = useState('');
  const [target, setTarget] = useState('');
  const [forget, setForget] = useState('');
  const [force, setForce] = useState(false);
  const [acceptLoss, setAcceptLoss] = useState(false);
  const [uncoordinated, setUncoordinated] = useState(false);
  const coordination = status.replication.coordination;
  // Servers older than this GUI have no coordination (and no UNCOORDINATED).
  const needsUncoordinated = coordination !== undefined && !coordination.coordinated;
  const primaries = others.filter((member) => member.role === 'primary' && member.state === 'healthy' && !member.fenced);
  const replication = status.replication;
  const blocked = busy || stale;

  // Promotion options never carry over to a later promotion: they are
  // cleared after every attempt and whenever this node's role changes.
  const clearPromotionOptions = useCallback(() => {
    setForce(false);
    setAcceptLoss(false);
    setUncoordinated(false);
  }, []);
  useEffect(() => {
    clearPromotionOptions();
  }, [replication.role, clearPromotionOptions]);
  // A chosen node that left its list (no longer a healthy primary, or
  // forgotten) is unselected, so no command names a node the list hides.
  useEffect(() => {
    if (target !== '' && !primaries.some((member) => member.id === target)) setTarget('');
  }, [primaries, target]);
  useEffect(() => {
    if (forget !== '' && !others.some((member) => member.id === forget)) setForget('');
  }, [others, forget]);

  // precheck (optional) runs after the confirmation, on fresh data: it
  // returns a reason to send nothing, or undefined to go ahead.
  async function run(command: string, confirmation?: string, precheck?: () => Promise<string | undefined>) {
    if (confirmation !== undefined && !window.confirm(confirmation)) return;
    setBusy(true);
    setResult(undefined);
    try {
      if (precheck !== undefined) {
        const reason = await precheck();
        if (reason !== undefined) {
          setResult({ ok: true, text: reason });
          onChanged();
          return;
        }
      }
      const response = await client.command(command);
      setResult(response.status === 'error' ? { ok: false, text: response.error } : { ok: true, text: response.output });
      onChanged();
    } catch (error) {
      setResult({ ok: false, text: error instanceof Error ? error.message : String(error) });
    } finally {
      setBusy(false);
    }
  }

  function migrate(event: FormEvent) {
    event.preventDefault();
    if (blocked || ranges.trim() === '' || target === '') return;
    void run(
      `CLUSTER MIGRATE ${ranges.trim()} ${target}`,
      `Move slots ${ranges.trim()} to ${shortId(target)}? Writes to those slots are paused (TRYAGAIN) while the keys are copied and verified.`,
    );
  }

  return (
    <section className="card">
      <h3 className="card__title">Administration</h3>
      <p className="muted small">
        Each action runs a CLUSTER command on this node ({shortId(status.self)}) and shows its answer. Nothing happens
        automatically: failover and slot moves are always started here or with the same commands.
      </p>
      <div className="toolbar">
        {status.shards.version === 0 && (
          <button
            type="button"
            className="button"
            disabled={blocked}
            onClick={() => void run('CLUSTER SETUP', 'Assign all hash slots evenly to the healthy primaries? Do this on empty nodes.')}
          >
            Assign slots (SETUP)
          </button>
        )}
        {status.shards.version !== 0 && replication.role === 'primary' && (
          <button
            type="button"
            className="button"
            disabled={blocked}
            onClick={() =>
              void run('CLUSTER REBALANCE', "Move this node's surplus slots to primaries below their share, one migration at a time?")
            }
          >
            Rebalance from this node
          </button>
        )}
        {replication.role === 'primary' && coordination?.coordinated === true && coordination.writeLease !== 'valid' && (
          <button
            type="button"
            className="button button--danger"
            disabled={blocked}
            onClick={() =>
              void run(
                'CLUSTER PROMOTE',
                'Reclaim the write lease for this primary? The voters must promise it a new epoch. If another node took over meanwhile, this is refused and this node steps down.',
                async () => {
                  const fresh = await client.cluster();
                  if (!fresh.enabled) return 'Clustering is off on this server now; nothing was sent.';
                  const lease = fresh.replication.coordination?.writeLease;
                  if (fresh.replication.role !== 'primary') return 'This node is no longer a primary; nothing was sent.';
                  if (lease === 'valid') return 'The write lease was renewed meanwhile; nothing was sent.';
                  return undefined;
                },
              )
            }
          >
            Reclaim write lease
          </button>
        )}
        {replication.role === 'primary' && replication.fenced && (
          <button
            type="button"
            className="button button--danger"
            disabled={blocked}
            onClick={() =>
              void run(
                'CLUSTER UNFENCE',
                `Allow writes again? This node is fenced because: ${replication.fenceReason}. If another primary of its group took over, both would accept writes.`,
              )
            }
          >
            Unfence writes
          </button>
        )}
      </div>

      {replication.role === 'replica' && (
        <div className="form-row">
          <label className="checkbox">
            <input type="checkbox" checked={force} onChange={(event) => setForce(event.target.checked)} /> Force (the primary
            still looks reachable)
          </label>
          <label className="checkbox">
            <input type="checkbox" checked={acceptLoss} onChange={(event) => setAcceptLoss(event.target.checked)} /> Accept
            data loss (this replica is behind)
          </label>
          {needsUncoordinated && (
            <label className="checkbox">
              <input type="checkbox" checked={uncoordinated} onChange={(event) => setUncoordinated(event.target.checked)} />{' '}
              Uncoordinated (no voters configured: I made sure the old primary is stopped and no other promotion runs)
            </label>
          )}
          <button
            type="button"
            className="button button--danger"
            disabled={blocked}
            onClick={() => {
              const command = [
                'CLUSTER PROMOTE',
                ...(force ? ['FORCE'] : []),
                ...(acceptLoss ? ['ACCEPT-DATA-LOSS'] : []),
                ...(needsUncoordinated && uncoordinated ? ['UNCOORDINATED'] : []),
              ].join(' ');
              const warnings = [
                acceptLoss
                  ? 'ACCEPT-DATA-LOSS: if this replica is behind, every write it has not received is lost for good, including acknowledged ones. The server reports how many.'
                  : 'The server refuses if it knows of a more complete copy, and reports its offset.',
                ...(force
                  ? ['FORCE: the old primary may still be reachable. With voters it can no longer write once its lease has run out; without voters, make sure it is stopped.']
                  : []),
                ...(needsUncoordinated && uncoordinated
                  ? ['UNCOORDINATED: no voters protect this promotion. If the old primary is still running, or another promotion runs, two primaries can accept writes (split brain) and writes are lost.']
                  : []),
              ];
              void run(
                command,
                `Promote this replica to primary?\n\n${warnings.join('\n\n')}\n\nMake sure clients can no longer reach the old primary.\n\nCommand: ${command}`,
              ).finally(clearPromotionOptions);
            }}
          >
            Promote this replica
          </button>
        </div>
      )}

      {status.shards.version !== 0 && replication.role === 'primary' && (
        <form className="form-row" onSubmit={migrate}>
          <label className="field">
            <span className="field__label">Slots to move (e.g. 0-99,200)</span>
            <input className="input" value={ranges} onChange={(event) => setRanges(event.target.value)} />
          </label>
          <label className="field">
            <span className="field__label">To primary</span>
            <select className="input" value={target} onChange={(event) => setTarget(event.target.value)}>
              <option value="">Choose…</option>
              {primaries.map((member) => (
                <option key={member.id} value={member.id}>
                  {shortId(member.id)} ({member.bus})
                </option>
              ))}
            </select>
          </label>
          <button type="submit" className="button button--accent" disabled={blocked || ranges.trim() === '' || target === ''}>
            Migrate
          </button>
        </form>
      )}

      {others.length > 0 && (
        <div className="form-row">
          <label className="field">
            <span className="field__label">Forget a node (removed nodes only)</span>
            <select className="input" value={forget} onChange={(event) => setForget(event.target.value)}>
              <option value="">Choose…</option>
              {others.map((member) => (
                <option key={member.id} value={member.id}>
                  {shortId(member.id)} ({member.state})
                </option>
              ))}
            </select>
          </label>
          <button
            type="button"
            className="button button--danger"
            disabled={blocked || forget === ''}
            onClick={() =>
              void run(
                `CLUSTER FORGET ${forget}`,
                `Remove ${shortId(forget)} from this node's member list? It is ignored for 60 s; forget it on every node.`,
              )
            }
          >
            Forget
          </button>
        </div>
      )}

      {result !== undefined && (
        <pre className={result.ok ? 'form-ok' : 'form-error'} role="status">
          {result.text}
        </pre>
      )}
    </section>
  );
}
