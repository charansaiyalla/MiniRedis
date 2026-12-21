import { useRef, useState, type FormEvent, type KeyboardEvent } from 'react';

import { describeError, type ApiClient } from '../api/client.ts';
import { entryFromResponse, isWriteCommand, type ConsoleEntry } from '../lib/consoleEntries.ts';
import { PROMPT, TerminalOutput } from './TerminalOutput.tsx';

interface CLIConsoleProps {
  client: ApiClient;
  connected: boolean;
  entries: ConsoleEntry[];
  onEntry: (entry: ConsoleEntry) => void;
  onClear: () => void;
  // Called after a command that may have changed the data succeeded.
  onDataChanged: () => void;
  // Called when a command could not reach the server.
  onRequestFailed: () => void;
}

const EXAMPLES = ['SET username Charan', 'GET username', 'EXISTS username', 'SIZE', 'HELP'];

let nextEntryId = 1;

export function CLIConsole({
  client,
  connected,
  entries,
  onEntry,
  onClear,
  onDataChanged,
  onRequestFailed,
}: CLIConsoleProps) {
  const [input, setInput] = useState('');
  // Commands sent but not answered yet. They run strictly one after another,
  // in the order typed, so fast typing never reorders or drops a command and
  // the input never has to be disabled (which would take away its focus).
  const [pending, setPending] = useState<string[]>([]);
  const queue = useRef<Promise<void>>(Promise.resolve());
  // Up/Down arrow recall of commands typed in this session (memory only).
  const [recall, setRecall] = useState<string[]>([]);
  const [recallIndex, setRecallIndex] = useState<number | undefined>(undefined);
  const inputRef = useRef<HTMLInputElement>(null);

  async function execute(commandLine: string) {
    const id = nextEntryId++;
    try {
      const response = await client.command(commandLine);
      onEntry(entryFromResponse(id, commandLine, response));
      if (response.status === 'success' && isWriteCommand(commandLine)) onDataChanged();
    } catch (error) {
      onEntry({ id, command: commandLine, kind: 'connection', text: describeError(error) });
      onRequestFailed();
    } finally {
      setPending((previous) => previous.slice(1));
    }
  }

  function submit(commandLine: string) {
    // Like the native CLI, a blank line does nothing.
    if (commandLine.trim() === '') return;
    setInput('');
    setRecallIndex(undefined);
    setRecall((previous) => (previous[previous.length - 1] === commandLine ? previous : [...previous, commandLine]));
    setPending((previous) => [...previous, commandLine]);
    queue.current = queue.current.then(() => execute(commandLine));
  }

  function handleSubmit(event: FormEvent) {
    event.preventDefault();
    submit(input);
  }

  function handleKeyDown(event: KeyboardEvent<HTMLInputElement>) {
    if (event.key !== 'ArrowUp' && event.key !== 'ArrowDown') return;
    if (recall.length === 0) return;
    event.preventDefault();
    if (event.key === 'ArrowUp') {
      const index = recallIndex === undefined ? recall.length - 1 : Math.max(0, recallIndex - 1);
      setRecallIndex(index);
      setInput(recall[index] ?? '');
    } else if (recallIndex !== undefined) {
      const index = recallIndex + 1;
      if (index >= recall.length) {
        setRecallIndex(undefined);
        setInput('');
      } else {
        setRecallIndex(index);
        setInput(recall[index] ?? '');
      }
    }
  }

  return (
    <div className="page page--console">
      <div className="page__head">
        <div>
          <h2 className="page__title">CLI Console</h2>
          <p className="page__subtitle">
            Commands run on the server's MiniRedis engine, through the same parser and command processor as the
            native CLI.
          </p>
        </div>
        <div className="page__actions">
          <button type="button" className="button" onClick={onClear} disabled={entries.length === 0}>
            Clear history
          </button>
        </div>
      </div>

      <div className="terminal card" onClick={() => inputRef.current?.focus()}>
        <TerminalOutput entries={entries} pendingCommands={pending} />
        <form className="terminal__input-row" onSubmit={handleSubmit}>
          <label htmlFor="console-input" className="terminal__prompt">
            {PROMPT}
          </label>
          <input
            id="console-input"
            ref={inputRef}
            className="terminal__input"
            value={input}
            onChange={(event) => {
              setInput(event.target.value);
              setRecallIndex(undefined);
            }}
            onKeyDown={handleKeyDown}
            placeholder={connected ? 'Type a command and press Enter' : 'Server disconnected'}
            autoComplete="off"
            autoCapitalize="off"
            autoCorrect="off"
            spellCheck={false}
            autoFocus
            aria-label="Command"
            aria-busy={pending.length > 0}
          />
        </form>
      </div>

      <div className="examples">
        <span className="muted small">Try:</span>
        {EXAMPLES.map((example) => (
          <button
            key={example}
            type="button"
            className="chip"
            onClick={() => {
              setInput(example);
              inputRef.current?.focus();
            }}
          >
            {example}
          </button>
        ))}
      </div>
      <p className="muted small">
        Session history is kept in this page only and disappears when you reload. The stored data stays on the
        server.
      </p>
    </div>
  );
}
