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
