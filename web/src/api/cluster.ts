// GET /api/cluster: types and response validation (docs/api.md). The
// answer is this node's view of the cluster; every figure comes from the
// server, nothing is computed here except what the page derives for display.

export type NodeStateName = 'starting' | 'joining' | 'healthy' | 'unhealthy' | 'unreachable' | 'leaving' | 'stopped';
export type ClusterHealth = 'ok' | 'degraded' | 'fail';
export type NodeRole = 'primary' | 'replica';

export interface ClusterMember {
  id: string;
  self: boolean;
  state: NodeStateName;
  role: NodeRole;
  bus: string;
  clientHost: string;
  respPort: number;
  tcpPort: number;
  httpPort: number;
  epoch: number;
  group: string;
  primaryId: string;
  replOffset: number;
  fenced: boolean;
  synced: boolean;
  mapVersion: number;
  startedUnixMs: number;
  lastHeardMsAgo: number; // -1: never
  failures: number;
  lastError: string;
}

export interface ReplicaLink {
  id: string;
  address: string;
  ackedOffset: number;
  lagRecords: number;
  lastSeenMsAgo: number;
  online: boolean;
  fullSync: boolean;
}

export interface ReplicationInfo {
  role: NodeRole;
  epoch: number;
  fenced: boolean;
  fenceReason: string;
  replId: string;
  offset: number;
  backlogFirstOffset: number;
  backlogBytes: number;
  minReplicas: number;
  replicas: ReplicaLink[];
  primaryAddress: string;
  primaryId: string;
  linkState: string;
  synced: boolean;
  primaryOffset: number;
  lagRecords: number;
  lagMs: number;
  syncBytesDone: number;
  syncBytesTotal: number;
  fullSyncs: number;
  partialSyncs: number;
  lastError: string;
  /** Promotion coordination; absent from servers older than this GUI. */
  coordination?: Coordination;
}

export interface Coordination {
  coordinated: boolean;
  voters: number;
  quorum: number;
  voter: boolean;
  leaseMs: number;
  /** A primary's write lease: valid, none or superseded ('' on a replica). */
  writeLease: string;
  leaseMsLeft: number;
  leaseConfirmedBy: number;
}

export interface SlotRangeOwner {
  first: number;
  last: number;
  owner: string;
}

export interface ShardInfo {
  version: number;
  hash: string;
  slotsAssigned: number;
  slotCount: number;
  conflict: boolean;
  conflictDetail: string;
  ranges: SlotRangeOwner[];
}

export interface MigrationInfo {
  id: string;
  ranges: string;
  source: string;
  target: string;
  phase: string;
  keysTotal: number;
  keysCopied: number;
  bytesCopied: number;
  error: string;
  startedUnixMs: number;
  finishedUnixMs: number;
}

export interface ClusterStatus {
  enabled: true;
  name: string;
  self: string;
  state: NodeStateName;
  health: ClusterHealth;
  problems: string[];
  members: ClusterMember[];
  replication: ReplicationInfo;
  shards: ShardInfo;
  migrations: MigrationInfo[];
  counters: Record<string, number>;
}

export type ClusterResponse = { enabled: false } | ClusterStatus;

type JsonObject = Record<string, unknown>;

function isObject(value: unknown): value is JsonObject {
  return typeof value === 'object' && value !== null && !Array.isArray(value);
}

function isInteger(value: unknown): value is number {
  return typeof value === 'number' && Number.isInteger(value);
}

const STATES: readonly string[] = ['starting', 'joining', 'healthy', 'unhealthy', 'unreachable', 'leaving', 'stopped'];

// Copies the listed fields after checking their types; undefined if any
// is missing or of the wrong type.
function pick<T>(value: unknown, strings: string[], integers: string[], booleans: string[]): T | undefined {
  if (!isObject(value)) return undefined;
  const out: JsonObject = {};
  for (const name of strings) {
    if (typeof value[name] !== 'string') return undefined;
    out[name] = value[name];
  }
  for (const name of integers) {
    if (!isInteger(value[name])) return undefined;
    out[name] = value[name];
  }
  for (const name of booleans) {
    if (typeof value[name] !== 'boolean') return undefined;
    out[name] = value[name];
  }
  return out as T;
}

function list<T>(value: unknown, parse: (item: unknown) => T | undefined): T[] | undefined {
  if (!Array.isArray(value)) return undefined;
  const out: T[] = [];
  for (const item of value) {
    const parsed = parse(item);
    if (parsed === undefined) return undefined;
    out.push(parsed);
  }
  return out;
}

function parseMember(value: unknown): ClusterMember | undefined {
  const member = pick<ClusterMember>(
    value,
    ['id', 'state', 'role', 'bus', 'clientHost', 'group', 'primaryId', 'lastError'],
    ['respPort', 'tcpPort', 'httpPort', 'epoch', 'replOffset', 'mapVersion', 'startedUnixMs', 'lastHeardMsAgo', 'failures'],
    ['self', 'fenced', 'synced'],
  );
  if (member === undefined || !STATES.includes(member.state)) return undefined;
  if (member.role !== 'primary' && member.role !== 'replica') return undefined;
  return member;
}

export function parseClusterResponse(body: unknown): ClusterResponse | undefined {
  if (!isObject(body) || typeof body.enabled !== 'boolean') return undefined;
  if (!body.enabled) return { enabled: false };
  if (typeof body.name !== 'string' || typeof body.self !== 'string' || typeof body.state !== 'string') {
    return undefined;
  }
  if (body.health !== 'ok' && body.health !== 'degraded' && body.health !== 'fail') return undefined;
  const problems = list(body.problems, (item) => (typeof item === 'string' ? item : undefined));
  const members = list(body.members, parseMember);
  const replication = pick<ReplicationInfo>(
    body.replication,
    ['role', 'fenceReason', 'replId', 'primaryAddress', 'primaryId', 'linkState', 'lastError'],
    [
      'epoch',
      'offset',
      'backlogFirstOffset',
      'backlogBytes',
      'minReplicas',
      'primaryOffset',
      'lagRecords',
      'lagMs',
      'syncBytesDone',
      'syncBytesTotal',
      'fullSyncs',
      'partialSyncs',
    ],
    ['fenced', 'synced'],
  );
  const replicas = isObject(body.replication)
    ? list(body.replication.replicas, (item) =>
        pick<ReplicaLink>(item, ['id', 'address'], ['ackedOffset', 'lagRecords', 'lastSeenMsAgo'], ['online', 'fullSync']),
      )
    : undefined;
  // Optional: a server without coordination support sends none.
  const coordination = isObject(body.replication)
    ? pick<Coordination>(
        body.replication.coordination,
        ['writeLease'],
        ['voters', 'quorum', 'leaseMs', 'leaseMsLeft', 'leaseConfirmedBy'],
        ['coordinated', 'voter'],
      )
    : undefined;
  const shards = pick<ShardInfo>(body.shards, ['hash', 'conflictDetail'], ['version', 'slotsAssigned', 'slotCount'], ['conflict']);
  const ranges = isObject(body.shards)
    ? list(body.shards.ranges, (item) => pick<SlotRangeOwner>(item, ['owner'], ['first', 'last'], []))
    : undefined;
  const migrations = list(body.migrations, (item) =>
    pick<MigrationInfo>(
      item,
      ['id', 'ranges', 'source', 'target', 'phase', 'error'],
      ['keysTotal', 'keysCopied', 'bytesCopied', 'startedUnixMs', 'finishedUnixMs'],
      [],
    ),
  );
  if (
    problems === undefined ||
    members === undefined ||
    replication === undefined ||
    replicas === undefined ||
    shards === undefined ||
    ranges === undefined ||
    migrations === undefined ||
    !STATES.includes(body.state)
  ) {
    return undefined;
  }
  const counters: Record<string, number> = {};
  if (isObject(body.counters)) {
    for (const [name, value] of Object.entries(body.counters)) {
      if (isInteger(value)) counters[name] = value;
    }
  }
  return {
    enabled: true,
    name: body.name,
    self: body.self,
    state: body.state as NodeStateName,
    health: body.health,
    problems,
    members,
    replication: { ...replication, replicas, ...(coordination ? { coordination } : {}) },
    shards: { ...shards, ranges },
    migrations,
    counters,
  };
}

// The first 8 characters of a node id, as the server's own messages show it.
export function shortId(id: string): string {
  return id.slice(0, 8);
}

// Slots per owner, largest first (for the shard table).
export function slotsByOwner(ranges: readonly SlotRangeOwner[]): Array<{ owner: string; slots: number }> {
  const totals = new Map<string, number>();
  for (const range of ranges) {
    totals.set(range.owner, (totals.get(range.owner) ?? 0) + (range.last - range.first + 1));
  }
  return [...totals.entries()]
    .map(([owner, slots]) => ({ owner, slots }))
    .sort((a, b) => b.slots - a.slots || a.owner.localeCompare(b.owner));
}
