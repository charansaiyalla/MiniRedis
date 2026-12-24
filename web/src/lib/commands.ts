// The MiniRedis commands, for the console's autocomplete and the role-aware
// UI. Mirrors src/parser/CommandTable.cpp and the access classes of
// src/security/Security.cpp; the server stays the authority (it refuses what
// a role may not run whatever the GUI shows).

import type { Role } from '../api/client.ts';

export type Access = 'read' | 'write' | 'admin' | 'public';

export interface CommandSpec {
  name: string;
  usage: string;
  summary: string;
  access: Access;
}

export const COMMANDS: readonly CommandSpec[] = [
  { name: 'SET', usage: 'SET key value [EX seconds]', summary: 'Store a value, replacing any value and TTL', access: 'write' },
  { name: 'GET', usage: 'GET key', summary: 'Return the value of key, or (nil)', access: 'read' },
  { name: 'DELETE', usage: 'DELETE key', summary: 'Remove key', access: 'write' },
  { name: 'EXISTS', usage: 'EXISTS key', summary: '1 if key exists, 0 otherwise', access: 'read' },
  { name: 'MSET', usage: 'MSET key value [key value ...]', summary: 'Store several pairs', access: 'write' },
  { name: 'MGET', usage: 'MGET key [key ...]', summary: 'Return several values', access: 'read' },
  { name: 'INCR', usage: 'INCR key', summary: 'Add 1 to an integer value', access: 'write' },
  { name: 'DECR', usage: 'DECR key', summary: 'Subtract 1 from an integer value', access: 'write' },
  { name: 'EXPIRE', usage: 'EXPIRE key seconds', summary: 'Make key expire after seconds', access: 'write' },
  { name: 'TTL', usage: 'TTL key', summary: 'Seconds left; -1 no TTL, -2 missing', access: 'read' },
  { name: 'PERSIST', usage: 'PERSIST key', summary: 'Remove the TTL of key', access: 'write' },
  { name: 'SIZE', usage: 'SIZE', summary: 'Number of stored keys', access: 'read' },
  { name: 'DBSIZE', usage: 'DBSIZE', summary: 'Same as SIZE', access: 'read' },
  { name: 'CLEAR', usage: 'CLEAR', summary: 'Remove all keys', access: 'admin' },
  { name: 'FLUSHDB', usage: 'FLUSHDB', summary: 'Same as CLEAR', access: 'admin' },
  { name: 'PING', usage: 'PING', summary: 'PONG if the database responds', access: 'read' },
  { name: 'INFO', usage: 'INFO', summary: 'Basic database information', access: 'read' },
  { name: 'COMMANDS', usage: 'COMMANDS', summary: 'All commands with their syntax', access: 'read' },
  // Read-only subcommands (INFO, NODES, HEALTH, ...) for every role; the
  // administrative ones (SETUP, MIGRATE, PROMOTE, ...) for admins only.
  { name: 'CLUSTER', usage: 'CLUSTER subcommand [arg ...]', summary: 'Cluster status; CLUSTER HELP lists subcommands', access: 'read' },
  { name: 'HELP', usage: 'HELP', summary: 'Help text', access: 'read' },
  { name: 'QUIT', usage: 'QUIT', summary: 'End the session (the server keeps running)', access: 'public' },
  { name: 'EXIT', usage: 'EXIT', summary: 'Same as QUIT here', access: 'public' },
];

const BY_NAME = new Map(COMMANDS.map((command) => [command.name, command]));

export function findCommand(name: string): CommandSpec | undefined {
  return BY_NAME.get(name.toUpperCase());
}

// The first word of a command line.
export function commandName(line: string): string {
  return line.trimStart().split(/\s/, 1)[0] ?? '';
}

// Whether `role` may run a command of class `access` (null role: no
// authentication on the server, everything is allowed).
export function roleAllows(role: Role | null, access: Access): boolean {
  if (role === null || access === 'public' || access === 'read') return true;
  if (access === 'write') return role === 'readwrite' || role === 'admin';
  return role === 'admin';
}

export function canWrite(role: Role | null): boolean {
  return roleAllows(role, 'write');
}

export function isAdmin(role: Role | null): boolean {
  return roleAllows(role, 'admin');
}

// Autocomplete for the first word: the commands starting with what was
// typed (case ignored), or none once the name is complete and followed by
// a space.
export function completions(line: string): CommandSpec[] {
  const trimmed = line.trimStart();
  if (trimmed === '' || /\s/.test(trimmed)) return [];
  const prefix = trimmed.toUpperCase();
  return COMMANDS.filter((command) => command.name.startsWith(prefix) && command.name !== prefix);
}

// The line after accepting a completion: the command name and a space.
export function applyCompletion(name: string): string {
  return `${name} `;
}

// The command being typed, for its usage hint.
export function usageHint(line: string): CommandSpec | undefined {
  return findCommand(commandName(line));
}
