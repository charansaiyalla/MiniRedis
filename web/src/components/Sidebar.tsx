export type Section = 'dashboard' | 'console' | 'keys' | 'monitoring' | 'cluster' | 'info' | 'settings';

export const SECTIONS: ReadonlyArray<{ id: Section; label: string; hint: string }> = [
  { id: 'dashboard', label: 'Dashboard', hint: 'Keys, memory, activity' },
  { id: 'console', label: 'CLI Console', hint: 'Run commands' },
  { id: 'keys', label: 'Key Browser', hint: 'Search stored entries' },
  { id: 'monitoring', label: 'Monitoring', hint: 'Throughput and latency' },
  { id: 'cluster', label: 'Cluster', hint: 'Nodes, replication, slots' },
  { id: 'info', label: 'Server Info', hint: 'Version, health, configuration' },
  { id: 'settings', label: 'Settings', hint: 'Updates, account, users' },
];

interface SidebarProps {
  active: Section;
  onSelect: (section: Section) => void;
}

export function Sidebar({ active, onSelect }: SidebarProps) {
  return (
    <nav className="sidebar" aria-label="Sections">
      <ul>
        {SECTIONS.map((section) => (
          <li key={section.id}>
            <button
              type="button"
              className={`sidebar__item${section.id === active ? ' sidebar__item--active' : ''}`}
              aria-current={section.id === active ? 'page' : undefined}
              onClick={() => onSelect(section.id)}
            >
              <span className="sidebar__label">{section.label}</span>
              <span className="sidebar__hint">{section.hint}</span>
            </button>
          </li>
        ))}
      </ul>
    </nav>
  );
}
