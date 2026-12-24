import { useCallback, useEffect, useRef, useState } from 'react';

import { apiClient } from './api/config.ts';
import { CLIConsole } from './components/CLIConsole.tsx';
import { Cluster } from './components/Cluster.tsx';
import { Dashboard } from './components/Dashboard.tsx';
import { Header } from './components/Header.tsx';
import { KeyBrowser } from './components/KeyBrowser.tsx';
import { LoginPage } from './components/LoginPage.tsx';
import { Monitoring } from './components/Monitoring.tsx';
import { DisconnectedNotice } from './components/Notice.tsx';
import { ServerInfo } from './components/ServerInfo.tsx';
import { Settings } from './components/Settings.tsx';
import { SECTIONS, Sidebar, type Section } from './components/Sidebar.tsx';
import { useConnection } from './hooks/useConnection.ts';
import { useSession } from './hooks/useSession.ts';
import { canWrite, isAdmin } from './lib/commands.ts';
import type { ConsoleEntry } from './lib/consoleEntries.ts';
import { addToHistory } from './lib/history.ts';
import { loadPollInterval, savePollInterval } from './lib/preferences.ts';

// The selected section is kept in the URL hash (#console...), so a reload
// stays on the same page. Only navigation state lives in the URL, never data.
function sectionFromHash(): Section {
  const id = window.location.hash.replace(/^#/, '');
  return SECTIONS.find((section) => section.id === id)?.id ?? 'dashboard';
}

export default function App() {
  const [section, setSection] = useState<Section>(sectionFromHash);
  const connection = useConnection(apiClient);
  const session = useSession(apiClient);
  const connected = connection.state === 'connected';
  // Incremented whenever the server's data may have changed, so the
  // dashboard and key browser fetch fresh figures.
  const [dataVersion, setDataVersion] = useState(0);
  const [intervalMs, setIntervalMs] = useState(loadPollInterval);
  const [paused, setPaused] = useState(false);
  // Console output and command history of this page session. Kept here so
  // they survive switching sections; never persisted.
  const [entries, setEntries] = useState<ConsoleEntry[]>([]);
  const [history, setHistory] = useState<string[]>([]);

  useEffect(() => {
    const onHashChange = () => setSection(sectionFromHash());
    window.addEventListener('hashchange', onHashChange);
    return () => window.removeEventListener('hashchange', onHashChange);
  }, []);

  // After reconnecting (e.g. the server was restarted), ask again who is
  // logged in and reload everything from the server.
  const wasConnected = useRef(connected);
  const { refresh: refreshSession } = session;
  useEffect(() => {
    if (connected && !wasConnected.current) {
      refreshSession();
      setDataVersion((version) => version + 1);
    }
    wasConnected.current = connected;
  }, [connected, refreshSession]);

  // A different user must not see the previous user's console.
  const username = session.session?.username ?? null;
  useEffect(() => {
    setEntries([]);
    setHistory([]);
  }, [username]);

  const select = useCallback((next: Section) => {
    setSection(next);
    window.history.replaceState(null, '', `#${next}`);
  }, []);

  const openConsole = useCallback(() => select('console'), [select]);
  const openMonitoring = useCallback(() => select('monitoring'), [select]);
  const dataChanged = useCallback(() => setDataVersion((version) => version + 1), []);
  const changeInterval = useCallback((ms: number) => {
    setIntervalMs(ms);
    savePollInterval(ms);
  }, []);

  if (session.status === 'loading') {
    return <p className="splash muted">Connecting to {apiClient.baseUrl}…</p>;
  }
  if (session.needsLogin) {
    return <LoginPage apiUrl={apiClient.baseUrl} expired={session.expired} onLogin={session.login} />;
  }

  const role = session.role;
  const authEnabled = session.session?.authEnabled === true;
  const user = authEnabled && username !== null && role !== null ? { name: username, role } : undefined;
  // Pages poll only when they can get an answer.
  const ready = connected && session.status === 'ready';

  return (
    <div className="app">
      <Header
        connection={connection.state}
        apiUrl={apiClient.baseUrl}
        paused={paused}
        onTogglePause={() => setPaused((value) => !value)}
        user={user}
        onLogout={authEnabled ? () => void session.logout() : undefined}
      />
      <div className="layout">
        <Sidebar active={section} onSelect={select} />
        <main className="main">
          {session.status === 'unreachable' && (
            <DisconnectedNotice apiUrl={apiClient.baseUrl} detail={session.error} />
          )}
          {section === 'dashboard' && (
            <Dashboard
              client={apiClient}
              connected={ready}
              dataVersion={dataVersion}
              intervalMs={intervalMs}
              paused={paused}
              canWrite={canWrite(role)}
              onOpenConsole={openConsole}
              onOpenMonitoring={openMonitoring}
              onRequestFailed={connection.checkNow}
            />
          )}
          {section === 'console' && (
            <CLIConsole
              client={apiClient}
              connected={ready}
              role={role}
              entries={entries}
              history={history}
              onEntry={(entry, commandLine) => {
                setEntries((previous) => [...previous, entry]);
                setHistory((previous) => addToHistory(previous, commandLine));
              }}
              onClear={() => setEntries([])}
              onDataChanged={dataChanged}
              onRequestFailed={connection.checkNow}
            />
          )}
          {section === 'keys' && (
            <KeyBrowser
              client={apiClient}
              connected={ready}
              dataVersion={dataVersion}
              intervalMs={intervalMs}
              paused={paused}
              canWrite={canWrite(role)}
              onOpenConsole={openConsole}
              onDataChanged={dataChanged}
              onRequestFailed={connection.checkNow}
            />
          )}
          {section === 'monitoring' && (
            <Monitoring
              client={apiClient}
              connected={ready}
              intervalMs={intervalMs}
              paused={paused}
              onRequestFailed={connection.checkNow}
            />
          )}
          {section === 'cluster' && (
            <Cluster
              client={apiClient}
              connected={ready}
              intervalMs={intervalMs}
              paused={paused}
              isAdmin={isAdmin(role)}
              onDataChanged={dataChanged}
              onRequestFailed={connection.checkNow}
            />
          )}
          {section === 'info' && (
            <ServerInfo client={apiClient} connected={ready} paused={paused} onRequestFailed={connection.checkNow} />
          )}
          {section === 'settings' && (
            <Settings
              client={apiClient}
              connected={ready}
              authEnabled={authEnabled}
              username={username}
              isAdmin={isAdmin(role)}
              intervalMs={intervalMs}
              paused={paused}
              onIntervalChange={changeInterval}
              onPausedChange={setPaused}
              onSessionChanged={refreshSession}
            />
          )}
        </main>
      </div>
    </div>
  );
}
