import { Pressable, StyleSheet, Text, View } from 'react-native';

import { useConnection } from '../store/AppStore';
import { colors } from './theme';

/** One line on how the hat is doing. Tapping it opens the Hat tab. */
export function ConnectionPill({ onPress }: { onPress: () => void }) {
  const { phase, status } = useConnection();

  let dot: string = colors.textDim;
  let label = 'Hat off';
  if (phase === 'connected' && status) {
    dot = status.recording ? colors.recording : colors.good;
    label = `${status.recording ? 'Recording' : 'Connected'} · ${status.battery_pct}%`;
  } else if (phase === 'searching') {
    dot = colors.warn;
    label = 'Looking for hat…';
  } else if (phase === 'lost') {
    dot = colors.warn;
    label = 'Reconnecting…';
  } else {
    label = 'Disconnected';
  }

  return (
    <Pressable
      onPress={onPress}
      hitSlop={8}
      style={({ pressed }) => [styles.pill, pressed && { opacity: 0.7 }]}
      accessibilityRole="button"
      accessibilityLabel={`${label}. Open hat settings.`}
    >
      <View style={[styles.dot, { backgroundColor: dot }]} />
      <Text style={styles.text}>{label}</Text>
    </Pressable>
  );
}

const styles = StyleSheet.create({
  pill: {
    flexDirection: 'row',
    alignItems: 'center',
    gap: 6,
    alignSelf: 'flex-start',
    backgroundColor: colors.surface,
    borderColor: colors.border,
    borderWidth: StyleSheet.hairlineWidth,
    borderRadius: 999,
    paddingHorizontal: 10,
    paddingVertical: 4,
  },
  dot: { width: 8, height: 8, borderRadius: 4 },
  text: { color: colors.text, fontSize: 12.5, fontWeight: '600' },
});
