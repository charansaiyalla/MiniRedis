import type { ReactNode } from 'react';

interface NoticeProps {
  tone: 'error' | 'info';
  title: string;
  children?: ReactNode;
}

export function Notice({ tone, title, children }: NoticeProps) {
  return (
    <div className={`notice notice--${tone}`} role={tone === 'error' ? 'alert' : 'note'}>
      <p className="notice__title">{title}</p>
      {children !== undefined && <div className="notice__body">{children}</div>}
    </div>
  );
}

export function DisconnectedNotice({ apiUrl, detail }: { apiUrl: string; detail?: string | undefined }) {
  return (
    <Notice tone="error" title="Cannot reach the MiniRedis server">
      <p>
        The GUI could not connect to <code>{apiUrl}</code>. Start the server (<code>MiniRedisServer</code>) or check{' '}
        <code>VITE_API_BASE_URL</code>. Nothing is shown here until the real server answers.
      </p>
      {detail !== undefined && <p className="muted">{detail}</p>}
    </Notice>
  );
}

// The server is connected, but this page's request failed: a refusal (403,
// 429), a server error, a timeout or an unexpected answer. Says so, instead
// of claiming the server cannot be reached; data still on the page is the
// last good answer.
export function RequestErrorNotice({ detail, hasData }: { detail: string; hasData: boolean }) {
  return (
    <Notice tone="error" title="This page could not be updated">
      <p>{detail}</p>
      {hasData && <p className="muted">What is shown below is the last answer that arrived, and may be out of date.</p>}
    </Notice>
  );
}
