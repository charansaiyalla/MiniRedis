import { useRef, useState, type FormEvent, type KeyboardEvent } from 'react';

import { describeError, type ApiClient, type Role } from '../api/client.ts';
import { applyCompletion, completions, roleAllows, usageHint } from '../lib/commands.ts';
import { displayText, entryFromResponse, isWriteCommand, type ConsoleEntry } from '../lib/consoleEntries.ts';
import { recallStep } from '../lib/history.ts';
import { PROMPT, TerminalOutput } from './TerminalOutput.tsx';

interface CLIConsoleProps {
  client: ApiClient;
  connected: boolean;
  role: Role | null; // null: authentication off
  entries: ConsoleEntry[];
  history: string[];
  onEntry: (entry: ConsoleEntry, commandLine: string) => void;
  onClear: () => void;
  // Called after a command that may have changed the data succeeded.
  onDataChanged: () => void;
  // Called when a command could not reach the server.
  onRequestFailed: () => void;
}

const EXAMPLES = ['SET username Charan', 'GET username', 'EXISTS username', 'TTL username', 'SIZE', 'INFO', 'HELP'];

let nextEntryId = 1;

export function CLIConsole({
  client,
  connected,
  role,
  entries,
  history,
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
  // Position in the history while recalling with Up/Down; undefined = new line.
  const [recallIndex, setRecallIndex] = useState<number | undefined>(undefined);
  const [selected, setSelected] = useState(0); // highlighted completion
  const [copied, setCopied] = useState<string | undefined>(undefined);
  const inputRef = useRef<HTMLInputElement>(null);

  const suggestions = completions(input);
  const hint = usageHint(input);

  async function execute(commandLine: string) {
    const id = nextEntryId++;
    try {
      const response = await client.command(commandLine);
      onEntry(entryFromResponse(id, commandLine, response), commandLine);
      if (response.status === 'success' && isWriteCommand(commandLine)) onDataChanged();
    } catch (error) {
      onEntry({ id, command: commandLine, kind: 'connection', text: describeError(error) }, commandLine);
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
    setPending((previous) => [...previous, commandLine]);
    queue.current = queue.current.then(() => execute(commandLine));
  }

  function handleSubmit(event: FormEvent) {
    event.preventDefault();
    submit(input);
  }

  function accept(name: string) {
    setInput(applyCompletion(name));
    setSelected(0);
    inputRef.current?.focus();
  }

  function handleKeyDown(event: KeyboardEvent<HTMLInputElement>) {
    if (event.key === 'Tab' && suggestions.length > 0) {
      event.preventDefault();
      accept(suggestions[Math.min(selected, suggestions.length - 1)]?.name ?? '');
      return;
    }
    if (event.key === 'Escape') {
      setInput('');
      setRecallIndex(undefined);
      return;
    }
    if (event.key !== 'ArrowUp' && event.key !== 'ArrowDown') return;
    event.preventDefault();
    // With completions shown, arrows move through them.
    if (suggestions.length > 1 && recallIndex === undefined) {
      const step = event.key === 'ArrowDown' ? 1 : -1;
      setSelected((index) => (index + step + suggestions.length) % suggestions.length);
      return;
    }
    const next = recallStep(history, recallIndex, event.key === 'ArrowUp' ? 'up' : 'down');
    setRecallIndex(next.index);
    setInput(next.line);
  }

  async function copy(text: string) {
    try {
      await navigator.clipboard.writeText(text);
      setCopied('Copied to the clipboard.');
    } catch {
      setCopied('The browser did not allow copying; select the text instead.');
    }
    setTimeout(() => setCopied(undefined), 2500);
  }

  const transcript = entries.map((entry) => `${PROMPT}${entry.command}\n${displayText(entry)}`).join('\n');
  const deniedHint = hint !== undefined && !roleAllows(role, hint.access);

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
          <button type="button" className="button" onClick={() => void copy(transcript)} disabled={entries.length === 0}>
            Copy all
          </button>
          <button type="button" className="button" onClick={onClear} disabled={entries.length === 0}>
            Clear output
          </button>
        </div>
      </div>

      {role === 'readonly' && (
        <p className="notice notice--info" role="note">
          Your account is read-only: commands that change data (SET, DELETE, …) are refused by the server.
        </p>
      )}

      <div className="terminal card" onClick={() => inputRef.current?.focus()}>
        <TerminalOutput entries={entries} pendingCommands={pending} onCopy={(text) => void copy(text)} />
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
              setSelected(0);
            }}
            onKeyDown={handleKeyDown}
            placeholder={connected ? 'Type a command; Tab completes, ↑/↓ recall history' : 'Server disconnected'}
            autoComplete="off"
            autoCapitalize="off"
            autoCorrect="off"
            spellCheck={false}
            autoFocus
            aria-label="Command"
            aria-busy={pending.length > 0}
            aria-autocomplete="list"
            aria-controls="console-completions"
            aria-expanded={suggestions.length > 0}
          />
        </form>
        {suggestions.length > 0 && (
          <ul id="console-completions" className="completions" role="listbox" aria-label="Matching commands">
            {suggestions.map((command, index) => (
              <li key={command.name} role="option" aria-selected={index === selected}>
                <button
                  type="button"
                  className={`completions__item${index === selected ? ' completions__item--selected' : ''}`}
                  onMouseDown={(event) => event.preventDefault()}
                  onClick={() => accept(command.name)}
                >
                  <code>{command.usage}</code>
                  <span className="muted small">{command.summary}</span>
                  {!roleAllows(role, command.access) && <span className="badge">not allowed</span>}
                </button>
              </li>
            ))}
          </ul>
        )}
        {suggestions.length === 0 && hint !== undefined && (
          <p className="terminal__hint">
            <code>{hint.usage}</code> · {hint.summary}
            {deniedHint && <span className="form-error"> · your role cannot run this command</span>}
          </p>
        )}
      </div>

      <div className="examples">
        <span className="muted small">Try:</span>
        {EXAMPLES.filter((example) => roleAllows(role, usageHint(example)?.access ?? 'read')).map((example) => (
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
      {copied !== undefined && (
        <p className="muted small" role="status">
          {copied}
        </p>
      )}
      <p className="muted small">
        Output and history are kept in this tab only (not saved) and disappear when you reload. The stored data stays
        on the server.
      </p>
    </div>
  );
}
