import { ReactNode } from 'react';
import {
  ActivityIndicator,
  Pressable,
  StyleSheet,
  Text,
  View,
  ViewStyle,
} from 'react-native';

import { radius, space } from './theme';
import { useTheme, themedStyles } from './ThemeProvider';

export function Card({ children, style }: { children: ReactNode; style?: ViewStyle }) {
  const styles = useStyles();
  return <View style={[styles.card, style]}>{children}</View>;
}

export function Button({
  title,
  onPress,
  variant = 'primary',
  disabled,
  busy,
  compact,
}: {
  title: string;
  onPress: () => void;
  variant?: 'primary' | 'secondary' | 'danger';
  disabled?: boolean;
  busy?: boolean;
  compact?: boolean;
}) {
  const styles = useStyles();
  const { colors } = useTheme();
  const bg =
    variant === 'primary'
      ? colors.accent
      : variant === 'danger'
        ? colors.bad
        : colors.surface;
  const color = variant === 'primary' ? colors.onAccent : variant === 'danger' ? colors.onBad : colors.text;

  return (
    <Pressable
      onPress={onPress}
      disabled={disabled || busy}
      accessibilityRole="button"
      accessibilityLabel={title}
      accessibilityState={{ disabled: !!(disabled || busy), busy: !!busy }}
      style={({ pressed }) => [
        styles.button,
        compact && styles.compact,
        variant === 'secondary' && styles.secondary,
        { backgroundColor: bg, opacity: disabled ? 0.4 : pressed ? 0.75 : 1 },
      ]}
    >
      {busy ? (
        <ActivityIndicator color={color} />
      ) : (
        <Text style={[styles.buttonText, compact && styles.compactText, { color }]}>{title}</Text>
      )}
    </Pressable>
  );
}

export function Row({
  label,
  value,
  tone,
}: {
  label: string;
  value: string;
  tone?: 'good' | 'warn' | 'bad';
}) {
  const styles = useStyles();
  const { colors, type } = useTheme();
  const color = tone ? colors[tone] : colors.text;
  return (
    <View style={styles.row}>
      <Text style={type.dim}>{label}</Text>
      <Text style={[type.body, { color }]}>{value}</Text>
    </View>
  );
}

export function Progress({ fraction }: { fraction: number }) {
  const styles = useStyles();
  const pct = Math.max(0, Math.min(1, fraction));
  return (
    <View style={styles.progressTrack} accessibilityRole="progressbar" accessibilityValue={{ min: 0, max: 100, now: Math.round(pct * 100) }}>
      <View style={[styles.progressFill, { width: `${pct * 100}%` }]} />
    </View>
  );
}

export function Banner({
  tone,
  children,
}: {
  tone: 'good' | 'warn' | 'bad';
  children: ReactNode;
}) {
  const styles = useStyles();
  const { colors, type } = useTheme();
  return (
    <View style={[styles.banner, { borderColor: colors[tone] }]}>
      <Text style={[type.body, { color: colors[tone] }]}>{children}</Text>
    </View>
  );
}

const useStyles = themedStyles((colors) => StyleSheet.create({
  card: {
    backgroundColor: colors.surface,
    borderRadius: radius.md,
    borderWidth: 1,
    borderColor: colors.border,
    padding: space.md,
    gap: space.sm,
  },
  button: {
    paddingVertical: 13,
    paddingHorizontal: space.lg,
    borderRadius: radius.sm,
    alignItems: 'center',
    justifyContent: 'center',
    minHeight: 46,
  },
  secondary: { borderWidth: 1, borderColor: colors.border },
  compact: { minHeight: 42, paddingVertical: 6, paddingHorizontal: space.sm },
  buttonText: { textAlign: 'center', fontSize: 15, fontWeight: '600' },
  compactText: { fontSize: 13 },
  row: {
    flexDirection: 'row',
    justifyContent: 'space-between',
    alignItems: 'center',
    paddingVertical: 3,
  },
  progressTrack: {
    height: 6,
    backgroundColor: colors.surfaceAlt,
    borderRadius: 3,
    overflow: 'hidden',
  },
  progressFill: { height: 6, backgroundColor: colors.accent },
  banner: {
    borderWidth: 1,
    borderRadius: radius.sm,
    padding: space.sm,
    paddingHorizontal: space.md,
  },
}));
