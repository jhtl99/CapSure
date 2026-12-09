import { useState } from 'react';
import { Alert, Pressable, ScrollView, StyleSheet, Text, TextInput, View } from 'react-native';
import { Image } from 'expo-image';

import { DEVICE_URL, MOCK_URL } from '../config';
import { useConnection, useDownloads, useLibrary, useStores } from '../store/AppStore';
import { deleteAllFromHat } from '../store/hatActions';
import { PhoneStorageCard } from '../ui/PhoneStorageCard';
import { Banner, Button, Progress, Row } from '../ui/components';
import { describeError } from '../ui/messages';
import { themedStyles, useTheme } from '../ui/ThemeProvider';
import { formatBytes, radius, space } from '../ui/theme';
import { ConnectScreen } from './ConnectScreen';

const BUFFER_SECONDS = 60;
const MODES = ['light', 'dark'] as const;

export function SettingsScreen({
  onOpenWifiTest,
  visible,
}: {
  onOpenWifiTest: () => void;
  visible: boolean;
}) {
  const { colors, type, mode, setMode } = useTheme();
  const styles = useStyles();
  const stores = useStores();
  const { connection } = stores;
  const { baseUrl, phase, status: lastStatus } = useConnection();
  const status = phase === 'connected' ? lastStatus : null;
  const lib = useLibrary();
  const jobs = useDownloads();
  const [wipe, setWipe] = useState<{ done: number; total: number } | null>(null);
  const [wipeMsg, setWipeMsg] = useState<string | null>(null);
  const [editedAddress, setEditedAddress] = useState<string | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [preview, setPreview] = useState<string | null>(null);

  const draft = editedAddress ?? baseUrl;
  const entries = Object.values(lib);
  const onHat = entries.filter((e) => e.onHat);
  const onlyOnHat = onHat.filter((e) => !e.local).length;
  const downloading = Object.values(jobs).some((j) => j.state === 'active');
  const ready = !!status?.recording && status.buffer_seconds >= BUFFER_SECONDS && status.buffer_healthy;

  function confirmWipe() {
    if (downloading) {
      Alert.alert('A download is running', 'Wait for it to finish, then try again.');
      return;
    }
    const lost = onlyOnHat === 0
      ? 'Every clip on it is already on this phone.'
      : `${onlyOnHat} ${onlyOnHat === 1 ? 'clip is' : 'clips are'} only on the hat and will be deleted permanently.`;
    Alert.alert('Delete all clips from the hat?', `${lost} Clips on this phone stay.`, [
      { text: 'Cancel', style: 'cancel' },
      { text: 'Delete all', style: 'destructive', onPress: () => void runWipe() },
    ]);
  }

  async function runWipe() {
    if (Object.values(stores.downloads.state.get()).some((j) => j.state === 'active')) {
      Alert.alert('A download is running', 'Wait for it to finish, then try again.');
      return;
    }
    setWipeMsg(null);
    setWipe({ done: 0, total: 0 });
    try {
      const r = await deleteAllFromHat(stores, (done, total) => setWipe({ done, total }));
      setWipeMsg(r.failed
        ? `Deleted ${r.deleted}. ${r.failed} could not be deleted. Try again.`
        : `Deleted ${r.deleted} ${r.deleted === 1 ? 'clip' : 'clips'} from the hat.`);
    } catch (e) {
      setWipeMsg(describeError(e));
    } finally {
      setWipe(null);
    }
  }

  function applyAddress(url: string) {
    try {
      connection.setBaseUrl(url);
      setEditedAddress(null);
      setError(null);
      setPreview(null);
    } catch (e) {
      setError(describeError(e));
    }
  }

  return (
    <ScrollView contentContainerStyle={styles.container} keyboardShouldPersistTaps="handled">
      <Text accessibilityRole="header" style={type.title}>Settings</Text>

      <View style={styles.section}>
        <Text accessibilityRole="header" style={styles.sectionTitle}>Appearance</Text>
        <View style={styles.row}>
          <Text style={type.body}>Theme</Text>
          <View style={styles.themeControl} accessibilityRole="radiogroup">
            {MODES.map((option) => (
              <Pressable
                key={option}
                accessibilityRole="radio"
                accessibilityState={{ checked: mode === option }}
                onPress={() => setMode(option)}
                style={[styles.themeOption, mode === option && styles.selected]}
              >
                <Text style={[styles.themeText, mode === option && styles.selectedText]}>
                  {option === 'light' ? 'Light' : 'Dark'}
                </Text>
              </Pressable>
            ))}
          </View>
        </View>
      </View>

      <View style={styles.section}>
        <Text accessibilityRole="header" style={styles.sectionTitle}>Hat</Text>
        {status ? (
          <>
            <Text style={type.heading}>
              {ready ? 'Ready to capture' : !status.recording ? 'Capture paused' : status.buffer_healthy ? 'Filling buffer' : 'Capture interrupted'}
            </Text>
            <Text style={type.dim}>
              {ready ? 'Last 60 seconds available' : `${status.buffer_seconds} of ${BUFFER_SECONDS} seconds buffered`}
            </Text>
            {!ready && status.recording && status.buffer_healthy ? (
              <Progress fraction={status.buffer_seconds / BUFFER_SECONDS} />
            ) : null}
            {!status.buffer_healthy ? <Text style={styles.warning}>Recent dropped frames may affect playback.</Text> : null}
            {status.recording ? (
              <Text style={type.dim}>Press the button on the hat after your shot to save the lead-up.</Text>
            ) : null}
          </>
        ) : <ConnectScreen />}
        {status ? <Button title="Disconnect hat" variant="secondary" onPress={() => connection.disconnect()} /> : null}
      </View>

      {status ? (
        <View style={styles.section}>
          <Text accessibilityRole="header" style={styles.sectionTitle}>Hat storage</Text>
          <Row label={status.storage_free_at_boot ? 'Space at startup' : 'Space available'} value={formatBytes(status.storage_free_mb * 1024 ** 2)} />
          <Row label="Total capacity" value={formatBytes(status.storage_total_mb * 1024 ** 2)} />
          <Row label="Clips on the hat" value={String(onHat.length)} />
          {wipe ? (
            <Text style={type.dim}>{wipe.total ? `Deleting ${wipe.done} of ${wipe.total}…` : 'Checking the hat…'}</Text>
          ) : wipeMsg ? <Text style={type.dim}>{wipeMsg}</Text> : null}
          <Button title="Delete all clips from the hat" variant="danger" onPress={confirmWipe} busy={!!wipe} disabled={onHat.length === 0} />
        </View>
      ) : null}

      <PhoneStorageCard visible={visible} />

      <View style={styles.section}>
        <Text accessibilityRole="header" style={styles.sectionTitle}>Host address</Text>
        <TextInput
          value={draft}
          onChangeText={setEditedAddress}
          onSubmitEditing={() => { if (draft !== baseUrl) applyAddress(draft); }}
          accessibilityLabel="Host address"
          autoCapitalize="none"
          autoCorrect={false}
          keyboardType="url"
          keyboardAppearance={mode}
          placeholder={DEVICE_URL}
          placeholderTextColor={colors.textDim}
          style={styles.input}
        />
        <View style={styles.presets}>
          <Pressable onPress={() => setEditedAddress(DEVICE_URL)} accessibilityRole="button" style={styles.link}>
            <Text style={styles.linkText}>Hat address</Text>
          </Pressable>
          <Pressable onPress={() => setEditedAddress(MOCK_URL)} accessibilityRole="button" style={styles.link}>
            <Text style={styles.linkText}>Mock address</Text>
          </Pressable>
        </View>
        <Button title="Use this address" onPress={() => applyAddress(draft)} disabled={draft === baseUrl} variant="secondary" />
        <Text style={type.dim}>For the mock server on a phone, use your laptop’s LAN IP on port 8080.</Text>
      </View>

      <View style={styles.section}>
        <Text accessibilityRole="header" style={styles.sectionTitle}>Hat diagnostics</Text>
        {status ? (
          <>
            <Row label="Firmware" value={status.fw_version} />
            <Row label="Device ID" value={status.device_id} />
            <Row label="Clock" value={status.clock_set ? 'Set from this phone' : 'Waiting for sync'} />
            <Row label="Uptime" value={`${status.uptime_s}s`} />
            <Row label="Dropped frames" value={String(status.dropped_frames)} />
          </>
        ) : null}
        <Button title="Check camera" variant="secondary" onPress={() => {
          setError(null);
          setPreview(`${baseUrl}/api/preview?t=${Date.now()}`);
        }} />
        {preview ? (
          <Image
            source={{ uri: preview }}
            style={styles.preview}
            contentFit="cover"
            cachePolicy="none"
            onError={() => setError('No picture from the camera. It may still be starting up.')}
          />
        ) : null}
        {error ? <Banner tone="bad">{error}</Banner> : null}
        <Button title="Wi-Fi diagnostics" variant="secondary" onPress={onOpenWifiTest} />
      </View>
    </ScrollView>
  );
}

const useStyles = themedStyles((colors) => StyleSheet.create({
  container: { padding: space.md, paddingTop: space.lg, paddingBottom: space.xl, gap: space.lg },
  section: { borderTopWidth: StyleSheet.hairlineWidth, borderTopColor: colors.border, paddingTop: space.md, gap: space.sm },
  sectionTitle: { color: colors.textDim, fontSize: 14, fontWeight: '600' },
  row: { flexDirection: 'row', alignItems: 'center', justifyContent: 'space-between', minHeight: 40 },
  themeControl: { flexDirection: 'row', borderRadius: radius.sm, borderWidth: 1, borderColor: colors.border, overflow: 'hidden' },
  themeOption: { alignItems: 'center', justifyContent: 'center', minWidth: 62, minHeight: 42, paddingHorizontal: space.sm, backgroundColor: colors.surface },
  selected: { backgroundColor: colors.accent },
  themeText: { color: colors.textDim, fontSize: 14, fontWeight: '600' },
  selectedText: { color: colors.onAccent },
  warning: { color: colors.warn, fontSize: 13 },
  input: { backgroundColor: colors.surface, borderRadius: radius.sm, borderWidth: 1, borderColor: colors.border, color: colors.text, padding: space.sm, fontSize: 15 },
  presets: { flexDirection: 'row', flexWrap: 'wrap', gap: space.md },
  link: { minHeight: 36, justifyContent: 'center', alignSelf: 'flex-start' },
  linkText: { color: colors.accent, fontSize: 14, fontWeight: '600' },
  preview: { width: '100%', aspectRatio: 4 / 3, borderRadius: radius.sm, backgroundColor: colors.surface },
}));
