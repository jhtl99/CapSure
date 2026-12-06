import { useState } from 'react';
import { ActivityIndicator, Pressable, ScrollView, StyleSheet, Text, TextInput, View } from 'react-native';
import { Image } from 'expo-image';

import { normalizeBaseUrl } from '../device/validate';
import { DEVICE_URL, HAT_NETWORK, HAT_PASSWORD, MOCK_URL } from '../config';
import { useConnection, useLibrary, useStores } from '../store/AppStore';
import { Banner, Button, Card, Row } from '../ui/components';
import { describeError } from '../ui/messages';
import { PhoneStorageCard } from '../ui/PhoneStorageCard';
import { colors, radius, space, type } from '../ui/theme';

/**
 * Getting the phone onto the hat. The steps are what a player does; the
 * connection manager keeps looking in the background, so coming back from
 * Wi-Fi settings is enough. Addresses and the mock live under Developer options.
 */
export function ConnectScreen({ onOpenWifiTest }: { onOpenWifiTest: () => void }) {
  const { connection } = useStores();
  const { phase, tries, baseUrl } = useConnection();
  const libraryCount = Object.keys(useLibrary()).length;
  const [busy, setBusy] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [devOpen, setDevOpen] = useState(baseUrl !== DEVICE_URL);
  const [draft, setDraft] = useState(baseUrl);
  const [preview, setPreview] = useState<string | null>(null);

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

  function applyAddress(url: string) {
    setDraft(url);
    try {
      connection.setBaseUrl(url);
      setError(null);
    } catch (e) {
      setError(describeError(e));
    }
  }

  function checkCamera() {
    try {
      setPreview(`${normalizeBaseUrl(baseUrl)}/api/preview?t=${Date.now()}`);
      setError(null);
    } catch (e) {
      setError(describeError(e));
    }
  }

  const looking = phase === 'searching' || phase === 'lost';
  const steps = [
    { title: 'Power on the hat', body: 'Its Wi-Fi network starts on its own a few seconds later.' },
    { title: `Join “${HAT_NETWORK}” in Wi-Fi settings`, body: `Password ${HAT_PASSWORD}. If your phone warns that the network has no internet, stay connected.` },
    { title: 'Come back here', body: 'CapSure connects on its own as soon as the hat answers.' },
  ];

  return (
    <ScrollView contentContainerStyle={styles.container} keyboardShouldPersistTaps="handled">
      <View style={{ gap: 4 }}>
        <Text style={styles.brand}>CapSure</Text>
        <Text style={type.dim}>Keep the shot you just played.</Text>
      </View>

      {looking ? (
        <View style={styles.searching}>
          <ActivityIndicator color={colors.accent} />
          <View style={{ flex: 1 }}>
            <Text style={type.body}>{phase === 'lost' ? 'Lost the hat, reconnecting…' : 'Looking for your hat…'}</Text>
            <Text style={type.dim}>
              {tries === 0 ? 'Checking now' : `Checked ${tries} ${tries === 1 ? 'time' : 'times'}, trying every few seconds`}
            </Text>
          </View>
        </View>
      ) : (
        <View style={styles.searching}>
          <View style={{ flex: 1 }}>
            <Text style={type.body}>Disconnected</Text>
            <Text style={type.dim}>Tap Connect now when you want to reconnect.</Text>
          </View>
        </View>
      )}

      {libraryCount > 0 ? (
        <Text style={type.dim}>
          {`Your ${libraryCount} ${libraryCount === 1 ? 'clip is' : 'clips are'} still in the Clips tab while the hat is away.`}
        </Text>
      ) : null}

      <Card>
        {steps.map((s, i) => (
          <View key={s.title} style={styles.step}>
            <View style={styles.stepNum}>
              <Text style={styles.stepNumText}>{i + 1}</Text>
            </View>
            <View style={{ flex: 1, gap: 2 }}>
              <Text style={type.heading}>{s.title}</Text>
              <Text style={type.dim}>{s.body}</Text>
            </View>
          </View>
        ))}
      </Card>

      {error ? <Banner tone="bad">{error}</Banner> : null}
      <Button title="Connect now" onPress={connectNow} busy={busy} />

      {libraryCount > 0 ? <PhoneStorageCard /> : null}

      <Pressable onPress={() => setDevOpen((o) => !o)} style={styles.devToggle} accessibilityRole="button">
        <Text style={type.dim}>{devOpen ? 'Developer options ▴' : 'Developer options ▾'}</Text>
      </Pressable>

      {devOpen ? (
        <Card>
          <Text style={type.heading}>Device address</Text>
          <TextInput
            value={draft}
            onChangeText={setDraft}
            onSubmitEditing={() => applyAddress(draft)}
            autoCapitalize="none"
            autoCorrect={false}
            keyboardType="url"
            returnKeyType="done"
            placeholder={DEVICE_URL}
            placeholderTextColor={colors.textDim}
            style={styles.input}
          />
          <View style={styles.presets}>
            <Text style={styles.preset} onPress={() => applyAddress(DEVICE_URL)}>
              hat (192.168.4.1)
            </Text>
            <Text style={styles.preset} onPress={() => applyAddress(MOCK_URL)}>
              mock server
            </Text>
            {draft !== baseUrl ? (
              <Text style={styles.preset} onPress={() => applyAddress(draft)}>
                use typed address
              </Text>
            ) : null}
          </View>
          <View style={{ gap: space.sm }}>
            <Button title="Check camera" variant="secondary" onPress={checkCamera} />
            <Button title="Wi-Fi test" variant="secondary" onPress={onOpenWifiTest} />
          </View>
          {preview ? (
            <Image
              source={{ uri: preview }}
              style={styles.preview}
              contentFit="cover"
              cachePolicy="none"
              onError={() => setError('No picture from the camera. It may still be starting up.')}
            />
          ) : null}
          <Row label="Mock" value="python3 mock-device/serve.py" />
          <Text style={type.dim}>
            On a real phone, point the address at your laptop's LAN IP (ipconfig getifaddr en0) on port
            8080 and keep both on the same Wi-Fi. localhost only works in a simulator.
          </Text>
        </Card>
      ) : null}
    </ScrollView>
  );
}

const styles = StyleSheet.create({
  container: { padding: space.lg, paddingTop: space.xl, paddingBottom: space.xl, gap: space.md },
  brand: { fontSize: 30, fontWeight: '800', color: colors.text, letterSpacing: -0.5 },
  searching: {
    flexDirection: 'row',
    alignItems: 'center',
    gap: space.md,
    padding: space.md,
    borderRadius: radius.md,
    backgroundColor: colors.surface,
    borderWidth: 1,
    borderColor: colors.border,
  },
  step: { flexDirection: 'row', gap: space.md, alignItems: 'flex-start', paddingVertical: 4 },
  stepNum: {
    width: 26,
    height: 26,
    borderRadius: 13,
    backgroundColor: colors.surfaceAlt,
    alignItems: 'center',
    justifyContent: 'center',
    marginTop: 1,
  },
  stepNumText: { color: colors.text, fontWeight: '700', fontSize: 13 },
  devToggle: { alignSelf: 'center', paddingVertical: space.sm },
  input: {
    backgroundColor: colors.surfaceAlt,
    borderRadius: 6,
    borderWidth: 1,
    borderColor: colors.border,
    color: colors.text,
    padding: 12,
    fontSize: 15,
  },
  presets: { flexDirection: 'row', gap: space.md },
  preset: { color: colors.accent, fontSize: 13, paddingVertical: 2 },
  preview: { width: '100%', aspectRatio: 4 / 3, borderRadius: 6, backgroundColor: colors.surfaceAlt },
});
