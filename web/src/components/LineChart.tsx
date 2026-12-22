import { useId, useState, type MouseEvent } from 'react';

import { niceTop } from '../lib/chart.ts';
import { formatTime } from '../lib/format.ts';

export interface ChartPoint {
  t: number; // Unix ms
  v: number | undefined; // a gap where undefined
}

interface LineChartProps {
  title: string;
  points: ChartPoint[];
  format: (value: number) => string;
  // Shown when there are fewer than two points.
  emptyText?: string;
}

// Close to the size a chart is drawn at in the two-column grid, so text
// stays readable when the SVG scales.
const WIDTH = 420;
const HEIGHT = 170;
const PAD = { top: 10, right: 12, bottom: 22, left: 70 };


// One series over time: a 2 px line in the accent colour, a recessive grid,
// a crosshair and tooltip on hover, and the numbers as a table for screen
// readers and copying. One series only, so no legend: the title names it.
export function LineChart({ title, points, format, emptyText = 'Collecting data…' }: LineChartProps) {
  const [hover, setHover] = useState<number | undefined>(undefined);
  const titleId = useId();
  const defined = points.filter((point): point is { t: number; v: number } => point.v !== undefined);

  if (points.length < 2 || defined.length === 0) {
    return (
      <figure className="chart card">
        <figcaption className="chart__title">{title}</figcaption>
        <p className="muted small chart__empty">{emptyText}</p>
      </figure>
    );
  }

  const first = points[0]?.t ?? 0;
  const last = points[points.length - 1]?.t ?? first + 1;
  const span = Math.max(last - first, 1);
  const max = Math.max(...defined.map((point) => point.v));
  const top = niceTop(max * 1.05);
  const plotW = WIDTH - PAD.left - PAD.right;
  const plotH = HEIGHT - PAD.top - PAD.bottom;
  const x = (t: number) => PAD.left + ((t - first) / span) * plotW;
  const y = (v: number) => PAD.top + plotH - (v / top) * plotH;

  // Separate path pieces around gaps.
  let path = '';
  let open = false;
  for (const point of points) {
    if (point.v === undefined) {
      open = false;
      continue;
    }
    path += `${open ? 'L' : 'M'}${x(point.t).toFixed(1)},${y(point.v).toFixed(1)} `;
    open = true;
  }

  const ticks = [0, top / 2, top];
  const hovered = hover === undefined ? undefined : points[hover];

  function onMove(event: MouseEvent<SVGRectElement>) {
    const box = event.currentTarget.getBoundingClientRect();
    const ratio = (event.clientX - box.left) / box.width;
    const t = first + ratio * span;
    let best = 0;
    for (let i = 1; i < points.length; i += 1) {
      if (Math.abs((points[i]?.t ?? 0) - t) < Math.abs((points[best]?.t ?? 0) - t)) best = i;
    }
    setHover(best);
  }

  return (
    <figure className="chart card" aria-labelledby={titleId}>
      <figcaption id={titleId} className="chart__title">
        {title}
        <span className="chart__current">
          {defined.length > 0 ? format(defined[defined.length - 1]?.v ?? 0) : '—'}
        </span>
      </figcaption>
      <div className="chart__plot">
        <svg viewBox={`0 0 ${WIDTH} ${HEIGHT}`} role="img" aria-label={`${title}, last ${points.length} readings`}>
          {ticks.map((tick) => (
            <g key={tick}>
              <line className="chart__grid" x1={PAD.left} x2={WIDTH - PAD.right} y1={y(tick)} y2={y(tick)} />
              <text className="chart__axis" x={PAD.left - 8} y={y(tick)} textAnchor="end" dominantBaseline="middle">
                {format(tick)}
              </text>
            </g>
          ))}
          <text className="chart__axis" x={PAD.left} y={HEIGHT - 4}>
            {formatTime(new Date(first))}
          </text>
          <text className="chart__axis" x={WIDTH - PAD.right} y={HEIGHT - 4} textAnchor="end">
            {formatTime(new Date(last))}
          </text>
          <path className="chart__line" d={path} />
          {hovered !== undefined && (
            <g>
              <line className="chart__crosshair" x1={x(hovered.t)} x2={x(hovered.t)} y1={PAD.top} y2={PAD.top + plotH} />
              {hovered.v !== undefined && (
                <circle className="chart__dot" cx={x(hovered.t)} cy={y(hovered.v)} r={4} />
              )}
            </g>
          )}
          <rect
            className="chart__hit"
            x={PAD.left}
            y={0}
            width={plotW}
            height={HEIGHT}
            onMouseMove={onMove}
            onMouseLeave={() => setHover(undefined)}
          />
        </svg>
        {hovered !== undefined && (
          <div
            className="chart__tooltip"
            style={{ left: `${(x(hovered.t) / WIDTH) * 100}%` }}
            role="status"
          >
            <span className="muted">{formatTime(new Date(hovered.t))}</span>
            <strong>{hovered.v === undefined ? 'no data' : format(hovered.v)}</strong>
          </div>
        )}
      </div>
      <details className="chart__table">
        <summary className="muted small">Show data</summary>
        <table className="kv">
          <thead>
            <tr>
              <th scope="col">Time</th>
              <th scope="col">{title}</th>
            </tr>
          </thead>
          <tbody>
            {points
              .slice()
              .reverse()
              .map((point) => (
                <tr key={point.t}>
                  <td>{formatTime(new Date(point.t))}</td>
                  <td>{point.v === undefined ? '—' : format(point.v)}</td>
                </tr>
              ))}
          </tbody>
        </table>
      </details>
    </figure>
  );
}
