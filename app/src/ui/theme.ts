export const palettes = {
  dark: {
    bg: '#121419',
    surface: '#1B1E25',
    surfaceAlt: '#202631',
    border: '#343945',
    text: '#F5F6F8',
    textDim: '#AAB2C0',
    accent: '#ADC7FF',
    onAccent: '#112342',
    good: '#80E4B4',
    warn: '#FFD193',
    bad: '#FF9CA3',
    onBad: '#301216',
  },
  light: {
    bg: '#F6F7FA',
    surface: '#FFFFFF',
    surfaceAlt: '#E8EEF8',
    border: '#D7DCE5',
    text: '#171E2B',
    textDim: '#515C70',
    accent: '#2858AD',
    onAccent: '#FFFFFF',
    good: '#1B6A4C',
    warn: '#7C4B0B',
    bad: '#A92838',
    onBad: '#FFFFFF',
  },
};

export type ThemeMode = keyof typeof palettes;
export type Palette = (typeof palettes)[ThemeMode];

export const space = { xs: 4, sm: 8, md: 16, lg: 24, xl: 32 };

export const radius = { sm: 6, md: 10, lg: 16 };

export const typography = (colors: Palette) => ({
  title: { fontSize: 36, fontWeight: '700' as const, letterSpacing: -1.6, color: colors.text },
  heading: { fontSize: 17, fontWeight: '600' as const, color: colors.text },
  body: { fontSize: 15, color: colors.text },
  dim: { fontSize: 13, color: colors.textDim },
  mono: { fontSize: 13, color: colors.textDim, fontFamily: 'Menlo' },
});

export function formatBytes(n: number): string {
  if (n < 1_000) return `${n} B`;
  if (n < 1_000_000) return `${(n / 1_000).toFixed(0)} KB`;
  if (n < 1_000_000_000) return `${(n / 1_000_000).toFixed(1)} MB`;
  return `${(n / 1_000_000_000).toFixed(1)} GB`;
}

export function formatDuration(ms: number): string {
  const total = Math.round(ms / 1000);
  const m = Math.floor(total / 60);
  const s = total % 60;
  return `${m}:${String(s).padStart(2, '0')}`;
}

export function formatWhen(unixMs: number): string {
  if (!unixMs) return 'time unknown';
  const d = new Date(unixMs);
  const now = new Date();
  const sameDay = d.toDateString() === now.toDateString();
  const time = d.toLocaleTimeString([], { hour: 'numeric', minute: '2-digit' });
  return sameDay ? `Today ${time}` : `${d.toLocaleDateString()} ${time}`;
}
