import type { ReactNode } from 'react';

interface StatCardProps {
  label: string;
  value: string;
  // Shown under the value: where the number comes from, or that it is an estimate.
  note: ReactNode;
  badge?: string;
  emphasis?: boolean;
}

export function StatCard({ label, value, note, badge, emphasis = false }: StatCardProps) {
  return (
    <section className={`card stat${emphasis ? ' stat--emphasis' : ''}`} aria-label={label}>
      <div className="stat__head">
        <h3 className="stat__label">{label}</h3>
        {badge !== undefined && <span className="badge">{badge}</span>}
      </div>
      <p className="stat__value">{value}</p>
      <p className="stat__note">{note}</p>
    </section>
  );
}
