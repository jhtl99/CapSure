import { useState } from 'react';
import { Alert, ScrollView, StyleSheet, Text, TextInput, View } from 'react-native';

import { DEVICE_URL, MOCK_URL } from '../config';
import type { DeviceStatus } from '../device/types';
import { useConnection, useDownloads, useLibrary, useStores } from '../store/AppStore';
import { deleteAllFromHat } from '../store/hatActions';
import { PhoneStorageCard } from '../ui/PhoneStorageCard';
import { Banner, Button, Card, Row } from '../ui/components';
import { describeError } from '../ui/messages';
import { colors, formatBytes, space, type } from '../ui/theme';

export function SettingsScreen({
  status,
  onOpenWifiTest,
}: {
  status: DeviceStatus;
  onOpenWifiTest: () => void;
}) {
  const stores = useStores();
  const { connection } = stores;
  const { baseUrl } = useConnection();
  const lib = useLibrary();
  const jobs = useDownloads();
  const [wipe, setWipe] = useState<{ done: number; total: number } | null>(null);
  const [wipeMsg, setWipeMsg] = useState<string | null>(null);
  const [draft, setDraft] = useState(baseUrl);
  const [error, setError] = useState<string | null>(null);

  const batteryTone =
    status.battery_pct > 40 ? 'good' : status.battery_pct > 15 ? 'warn' : 'bad';
  const entries = Object.values(lib);

  const onHat = entries.filter((e) => e.onHat);
  const onlyOnHat = onHat.filter((e) => !e.local).length;
  const downloading = Object.values(jobs).some((j) => j.state === 'active');

  function confirmWipe() {
    if (downloading) {
      Alert.alert('A download is running', 'Wait for it to finish, then try again.');
      return;
    }
    const lost =
      onlyOnHat === 0
        ? 'Every clip on it is already on this phone.'
        : `${onlyOnHat} ${onlyOnHat === 1 ? 'clip is' : 'clips are'} not on this phone and will be gone for good.`;
    Alert.alert('Delete all clips from the hat?', `${lost} Clips on this phone stay.`, [
      { text: 'Cancel', style: 'cancel' },
      { text: 'Delete all', style: 'destructive', onPress: () => void runWipe() },
    ]);
  }

  async function runWipe() {
    setWipeMsg(null);
    setWipe({ done: 0, total: 0 });
    try {
      const r = await deleteAllFromHat(stores, (done, total) => setWipe({ done, total }));
      setWipeMsg(
        r.failed
          ? `Deleted ${r.deleted}. ${r.failed} could not be deleted; try again.`
          : `Deleted ${r.deleted} ${r.deleted === 1 ? 'clip' : 'clips'} from the hat.`
      );
    } catch (e) {
      setWipeMsg(describeError(e));
    } finally {
      setWipe(null);
    }
  }

  function applyAddress() {
    try {
      connection.setBaseUrl(draft);
      setError(null);
    } catch (e) {
      setError(describeError(e));
    }
  }

  return (
    <ScrollView contentContainerStyle={styles.container} keyboardShouldPersistTaps="handled">
      <Text style={type.title}>Hat</Text>
      <Text style={type.dim}>Connected. The hat, and where the app looks for it.</Text>

      <Card style={{ marginTop: space.lg }}>
        <Text style={type.heading}>Host address</Text>
        <TextInput
          value={draft}
          onChangeText={setDraft}
          autoCapitalize="none"
          autoCorrect={false}
          keyboardType="url"
          placeholder="http://192.168.4.1"
          placeholderTextColor={colors.textDim}
          style={styles.input}
        />
        <View style={styles.presets}>
          <Text style={type.dim}>Presets</Text>
          <View style={{ flexDirection: 'row', gap: space.sm }}>
            <Text style={styles.preset} onPress={() => setDraft(DEVICE_URL)}>
              device
            </Text>
            <Text style={styles.preset} onPress={() => setDraft(MOCK_URL)}>
              mock
            </Text>
          </View>
        </View>
        {error ? <Banner tone="bad">{error}</Banner> : null}
        <Button title="Use this address" onPress={applyAddress} disabled={draft === baseUrl} />
        <Text style={type.dim}>
          On a phone, use your laptop's LAN address and stay on the same Wi-Fi.
          localhost only works in a simulator.
        </Text>
      </Card>

      <Card>
        <View style={styles.headerRow}>
          <View style={{ flexDirection: 'row', alignItems: 'center', gap: 8 }}>
            <View
              style={[
                styles.dot,
                { backgroundColor: status.recording ? colors.recording : colors.textDim },
              ]}
            />
            <Text style={type.heading}>{status.recording ? 'Buffering' : 'Idle'}</Text>
          </View>
          <Text style={type.dim}>{status.device_id}</Text>
        </View>

        <Row label="Battery" value={`${status.battery_pct}%`} tone={batteryTone} />
        <Row label="Buffer" value={`${status.buffer_seconds}s rolling`} />
        <Row label={status.storage_free_at_boot ? 'Free at startup' : 'Storage free'} value={`${status.storage_free_mb} MB`} />
        <Row
          label="Clock"
          value={status.clock_set ? 'Set from this phone' : 'Not set yet'}
          tone={status.clock_set ? 'good' : 'warn'}
        />
        <Row label="Firmware" value={status.fw_version} />
        <Row label="Uptime" value={`${status.uptime_s}s`} />

        {!status.buffer_healthy || status.dropped_frames > 0 ? (
          <Banner tone="warn">
            {`Buffer is dropping frames (${status.dropped_frames} so far). A press ` +
              `right now might not capture cleanly.`}
          </Banner>
        ) : null}
      </Card>

      <Card>
        <Text style={type.heading}>Hat storage</Text>
        <Row label="Clips on the hat" value={`${onHat.length} (${onlyOnHat} not on this phone)`} />
        <Row label={status.storage_free_at_boot ? 'Free at startup' : 'Free'} value={`${status.storage_free_mb} of ${status.storage_total_mb} MB`} />
        {wipe ? (
          <Text style={type.body}>{wipe.total ? `Deleting ${wipe.done} of ${wipe.total}…` : 'Checking the hat…'}</Text>
        ) : wipeMsg ? (
          <Text style={type.dim}>{wipeMsg}</Text>
        ) : null}
        <Button
          title="Delete all clips from the hat"
          variant="danger"
          onPress={confirmWipe}
          busy={!!wipe}
          disabled={onHat.length === 0}
        />
      </Card>

<PhoneStorageCard />

      <Button title="Wi-Fi test" variant="secondary" onPress={onOpenWifiTest} />
      <Button title="Disconnect" variant="secondary" onPress={() => connection.disconnect()} />
    </ScrollView>
  );
}

const styles = StyleSheet.create({
  container: { padding: space.lg, paddingTop: space.xl, paddingBottom: space.xl, gap: space.md },
  input: {
    backgroundColor: colors.surfaceAlt,
    borderRadius: 6,
    borderWidth: 1,
    borderColor: colors.border,
    color: colors.text,
    padding: 12,
    fontSize: 15,
  },
  presets: {
    flexDirection: 'row',
    justifyContent: 'space-between',
    alignItems: 'center',
  },
  preset: {
    color: colors.accent,
    fontSize: 13,
    paddingHorizontal: 8,
    paddingVertical: 2,
  },
  headerRow: {
    flexDirection: 'row',
    justifyContent: 'space-between',
    alignItems: 'center',
  },
  dot: { width: 9, height: 9, borderRadius: 5 },
});
