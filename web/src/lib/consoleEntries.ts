import type { CommandResponse } from '../api/client.ts';

// One executed command in the web console, as the native CLI would print it.
export interface ConsoleEntry {
  id: number;
  command: string;
  // success / exit: the engine's output; error: the engine's error message;
  // connection: the request never reached the engine.
  kind: 'success' | 'error' | 'exit' | 'connection';
  text: string;
}

export function entryFromResponse(id: number, command: string, response: CommandResponse): ConsoleEntry {
  switch (response.status) {
    case 'success':
      return { id, command, kind: 'success', text: response.output };
    case 'exit':
      return { id, command, kind: 'exit', text: response.output };
    case 'error':
      return { id, command, kind: 'error', text: response.error };
  }
}

// The text the native CLI prints for an entry (errors get the "Error: " prefix).
export function displayText(entry: ConsoleEntry): string {
  return entry.kind === 'error' || entry.kind === 'connection' ? `Error: ${entry.text}` : entry.text;
}

// Commands that may change the stored data or the cluster. After one of them
// succeeds the dashboard, key browser and cluster page reload from the
// server (CLUSTER covers MIGRATE, SETUP, PROMOTE and the other admin
// subcommands; reloading after a read-only CLUSTER INFO costs one request).
const WRITE_COMMANDS = new Set([
  'SET',
  'MSET',
  'INCR',
  'DECR',
  'DELETE',
  'CLEAR',
  'FLUSHDB',
  'EXPIRE',
  'PERSIST',
  'CLUSTER',
]);

export function isWriteCommand(commandLine: string): boolean {
  const name = commandLine.trimStart().split(/\s/, 1)[0] ?? '';
  return WRITE_COMMANDS.has(name.toUpperCase());
}
