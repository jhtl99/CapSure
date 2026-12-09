import { useState } from 'react';
import { StyleSheet, Text, View } from 'react-native';

import { HAT_NETWORK } from '../config';
import { useConnection, useStores } from '../store/AppStore';
import { Banner, Button } from '../ui/components';
import { describeError } from '../ui/messages';
import { themedStyles, useTheme } from '../ui/ThemeProvider';
import { radius, space } from '../ui/theme';

export function ConnectScreen() {
  const { connection } = useStores();
  const { phase } = useConnection();
  const { type } = useTheme();
  const styles = useStyles();
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);

  async function connectNow() {
    setBusy(true);
    setError(null);
    try {
      await connection.connectNow();
    } catch (e) {
      setError(describeError(e));
    } finally {
      setBusy(false);
    }
  }

  return (
    <View style={styles.content}>
      <Text style={type.heading}>{phase === 'lost' ? 'Reconnecting to your hat' : 'Join the hat’s Wi-Fi'}</Text>
      <Text style={type.dim}>
        Power on the hat, join its network in Wi-Fi settings, then return here. If your phone says
        the network has no internet, stay connected.
      </Text>
      <View style={styles.network}>
        <Text style={type.body} selectable>{HAT_NETWORK}</Text>
      </View>
      {error ? <Banner tone="bad">{error}</Banner> : null}
      <Button title={phase === 'lost' ? 'Check connection' : 'Connect now'} onPress={connectNow} busy={busy} />
    </View>
  );
}

const useStyles = themedStyles((colors) => StyleSheet.create({
  content: { gap: space.sm },
  network: {
    padding: space.sm,
    gap: space.xs,
    borderWidth: 1,
    borderColor: colors.border,
    borderRadius: radius.sm,
    backgroundColor: colors.surface,
  },
}));
