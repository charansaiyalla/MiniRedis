import { useEffect, useRef } from 'react';

import { displayText, type ConsoleEntry } from '../lib/consoleEntries.ts';

export const PROMPT = 'miniredis> ';

// Same banner as the native CLI.
const BANNER = 'MiniRedis - In-Memory Key-Value Store\nType HELP for available commands.';

interface TerminalOutputProps {
  entries: ConsoleEntry[];
  pendingCommands: string[];
  onCopy: (text: string) => void;
}

export function TerminalOutput({ entries, pendingCommands, onCopy }: TerminalOutputProps) {
  const endRef = useRef<HTMLDivElement>(null);

  useEffect(() => {
    endRef.current?.scrollIntoView({ block: 'end' });
  }, [entries, pendingCommands]);

  return (
    <div className="terminal__output" role="log" aria-label="Command output" aria-live="polite">
      <pre className="terminal__line terminal__line--banner">{BANNER}</pre>
      {entries.map((entry) => (
        <div key={entry.id} className="terminal__entry">
          <pre className="terminal__line terminal__line--command">
            <span className="terminal__prompt">{PROMPT}</span>
            {entry.command}
          </pre>
          <button
            type="button"
            className="terminal__copy"
            onClick={(event) => {
              event.stopPropagation();
              onCopy(displayText(entry));
            }}
            title="Copy this output"
            aria-label={`Copy the output of ${entry.command}`}
          >
            Copy
          </button>
          {/* An empty output (e.g. GET of an empty value) prints an empty line, as in the CLI. */}
          <pre className={`terminal__line terminal__line--${entry.kind}`}>{displayText(entry) || '\u00a0'}</pre>
          {entry.kind === 'exit' && (
            <pre className="terminal__line terminal__line--note">
              (The shared server keeps running. This console stays open; type another command to continue.)
            </pre>
          )}
        </div>
      ))}
      {pendingCommands.map((command, index) => (
        <pre key={index} className="terminal__line terminal__line--command">
          <span className="terminal__prompt">{PROMPT}</span>
          {command}
        </pre>
      ))}
      <div ref={endRef} />
    </div>
  );
}
