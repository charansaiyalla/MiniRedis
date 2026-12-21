import { useCallback, useEffect, useRef, useState } from 'react';

import { apiClient } from './api/config.ts';
import { CLIConsole } from './components/CLIConsole.tsx';
import { Dashboard } from './components/Dashboard.tsx';
import { Header } from './components/Header.tsx';
import { KeyBrowser } from './components/KeyBrowser.tsx';
import { SECTIONS, Sidebar, type Section } from './components/Sidebar.tsx';
import { useConnection } from './hooks/useConnection.ts';
import type { ConsoleEntry } from './lib/consoleEntries.ts';

// The selected section is kept in the URL hash (#console...), so a reload
// stays on the same page. Only navigation state lives in the URL, never data.
function sectionFromHash(): Section {
  const id = window.location.hash.replace(/^#/, '');
  return SECTIONS.find((section) => section.id === id)?.id ?? 'dashboard';
}

export default function App() {
  const [section, setSection] = useState<Section>(sectionFromHash);
  const connection = useConnection(apiClient);
  const connected = connection.state === 'connected';
  // Incremented whenever the server's data may have changed, so the
  // dashboard and key browser fetch fresh figures.
  const [dataVersion, setDataVersion] = useState(0);
  // Console history of this page session. Kept here so it survives switching
  // sections; never persisted.
  const [entries, setEntries] = useState<ConsoleEntry[]>([]);

  useEffect(() => {
    const onHashChange = () => setSection(sectionFromHash());
    window.addEventListener('hashchange', onHashChange);
    return () => window.removeEventListener('hashchange', onHashChange);
  }, []);

  // After reconnecting (e.g. the server was restarted, and is now empty),
  // reload everything from the server.
  const wasConnected = useRef(connected);
  useEffect(() => {
    if (connected && !wasConnected.current) setDataVersion((version) => version + 1);
    wasConnected.current = connected;
  }, [connected]);

  const select = useCallback((next: Section) => {
    setSection(next);
    window.history.replaceState(null, '', `#${next}`);
  }, []);

  const openConsole = useCallback(() => select('console'), [select]);
  const dataChanged = useCallback(() => setDataVersion((version) => version + 1), []);

  return (
    <div className="app">
      <Header connection={connection.state} apiUrl={apiClient.baseUrl} />
      <div className="layout">
        <Sidebar active={section} onSelect={select} />
        <main className="main">
          {section === 'dashboard' && (
            <Dashboard
              client={apiClient}
              connected={connected}
              dataVersion={dataVersion}
              onOpenConsole={openConsole}
              onRequestFailed={connection.checkNow}
            />
          )}
          {section === 'console' && (
            <CLIConsole
              client={apiClient}
              connected={connected}
              entries={entries}
              onEntry={(entry) => setEntries((previous) => [...previous, entry])}
              onClear={() => setEntries([])}
              onDataChanged={dataChanged}
              onRequestFailed={connection.checkNow}
            />
          )}
          {section === 'keys' && (
            <KeyBrowser
              client={apiClient}
              connected={connected}
              dataVersion={dataVersion}
              onOpenConsole={openConsole}
              onRequestFailed={connection.checkNow}
            />
          )}
        </main>
      </div>
    </div>
  );
}
