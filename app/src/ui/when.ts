import type { LibraryEntry } from '../store/library';

export function clockTime(ms: number): string {
  return new Date(ms).toLocaleTimeString([], { hour: 'numeric', minute: '2-digit' });
}

export function dayLabel(ms: number): string {
  const d = new Date(ms);
  const today = new Date();
  const yesterday = new Date(today.getTime() - 86_400_000);
  if (d.toDateString() === today.toDateString()) return 'Today';
  if (d.toDateString() === yesterday.toDateString()) return 'Yesterday';
  return d.toLocaleDateString([], { weekday: 'short', month: 'short', day: 'numeric' });
}

/** "8:41 PM", or "before 8:41 PM" when the hat never knew the time. */
export function shortWhen(e: Pick<LibraryEntry, 'timeMs' | 'timeSource'>): string {
  if (!e.timeMs) return 'time unknown';
  return e.timeSource === 'before' ? `before ${clockTime(e.timeMs)}` : clockTime(e.timeMs);
}

/** "Today 8:41 PM", with the day when it is not today. */
export function longWhen(e: Pick<LibraryEntry, 'timeMs' | 'timeSource'>): string {
  if (!e.timeMs) return 'Time unknown';
  const t = `${dayLabel(e.timeMs)} ${clockTime(e.timeMs)}`;
  return e.timeSource === 'before' ? `Before ${t.charAt(0).toLowerCase()}${t.slice(1)}` : t;
}
