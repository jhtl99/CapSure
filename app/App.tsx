import { useEffect, useRef, useState } from 'react';
import { SafeAreaView, StatusBar, StyleSheet, Pressable, Text, View } from 'react-native';

import { AppStoreProvider, useConnection, useStores } from './src/store/AppStore';
import { ConnectScreen } from './src/screens/ConnectScreen';
import { GalleryScreen } from './src/screens/GalleryScreen';
import { PlayerScreen } from './src/screens/PlayerScreen';
import { SettingsScreen } from './src/screens/SettingsScreen';
import { WifiTestScreen } from './src/screens/WifiTestScreen';
import { colors, space, type } from './src/ui/theme';

type Tab = 'clips' | 'hat';

export default function App() {
  return (
    <AppStoreProvider>
      <Shell />
    </AppStoreProvider>
  );
}

/**
 * Two tabs that stay mounted (so each keeps its scroll position and nothing
 * reloads when you switch), with the player and the Wi-Fi test drawn on top.
 * Everything long-lived -- the connection, the clips, downloads -- is in the
 * store, so opening or closing a screen never starts or loses work.
 */
function Shell() {
  const { library } = useStores();
  const conn = useConnection();
  const [tab, setTab] = useState<Tab>(() =>
    Object.keys(library.state.get()).length ? 'clips' : 'hat'
  );
  const [player, setPlayer] = useState<{ keys: string[]; key: string } | null>(null);
  const [wifiTest, setWifiTest] = useState(false);

  // The first connection (and the first after Disconnect) lands on Clips.
  // Reconnecting after a blip does not move you.
  const jumpOnConnect = useRef(true);
  useEffect(() => {
    if (conn.phase === 'off') jumpOnConnect.current = true;
    if (conn.phase === 'connected' && jumpOnConnect.current) {
      jumpOnConnect.current = false;
      setTab('clips');
    }
  }, [conn.phase]);

  const hatContent =
    conn.phase === 'connected' && conn.status ? (
      <SettingsScreen status={conn.status} onOpenWifiTest={() => setWifiTest(true)} />
    ) : (
      <ConnectScreen onOpenWifiTest={() => setWifiTest(true)} />
    );

  return (
    <SafeAreaView style={styles.root}>
      <StatusBar barStyle="light-content" />
      <View style={styles.shell}>
        <View style={styles.body}>
          <View style={[styles.page, tab !== 'clips' && styles.hidden]}>
            <GalleryScreen
              onOpenClip={(key, keys) => setPlayer({ key, keys })}
              onOpenHat={() => setTab('hat')}
            />
          </View>
          <View style={[styles.page, tab !== 'hat' && styles.hidden]}>{hatContent}</View>
        </View>
        <TabBar tab={tab} onChange={setTab} connected={conn.phase === 'connected'} />

        {player ? (
          <View style={styles.overlay}>
            <PlayerScreen keys={player.keys} startKey={player.key} onBack={() => setPlayer(null)} />
          </View>
        ) : null}
        {wifiTest ? (
          <View style={styles.overlay}>
            <WifiTestScreen onBack={() => setWifiTest(false)} />
          </View>
        ) : null}
      </View>
    </SafeAreaView>
  );
}

function TabBar({
  tab,
  onChange,
  connected,
}: {
  tab: Tab;
  onChange: (tab: Tab) => void;
  connected: boolean;
}) {
  return (
    <View style={styles.tabs}>
      <TabButton label="Clips" active={tab === 'clips'} onPress={() => onChange('clips')} />
      <TabButton
        label={connected ? 'Hat' : 'Hat · connect'}
        active={tab === 'hat'}
        onPress={() => onChange('hat')}
      />
    </View>
  );
}

function TabButton({
  label,
  active,
  onPress,
}: {
  label: string;
  active: boolean;
  onPress: () => void;
}) {
  return (
    <Pressable onPress={onPress} style={styles.tab}>
      <Text style={[type.body, styles.tabLabel, active && styles.tabLabelActive]}>{label}</Text>
      <View style={[styles.tabMark, active && styles.tabMarkActive]} />
    </Pressable>
  );
}

const styles = StyleSheet.create({
  root: { flex: 1, backgroundColor: colors.bg },
  shell: { flex: 1 },
  body: { flex: 1 },
  page: { position: 'absolute', top: 0, left: 0, right: 0, bottom: 0 },
  hidden: { display: 'none' },
  overlay: { position: 'absolute', top: 0, left: 0, right: 0, bottom: 0, backgroundColor: colors.bg },
  tabs: {
    flexDirection: 'row',
    borderTopWidth: StyleSheet.hairlineWidth,
    borderTopColor: colors.border,
    backgroundColor: colors.surface,
    paddingBottom: space.xs,
  },
  tab: { flex: 1, alignItems: 'center', paddingTop: 10, gap: 6 },
  tabLabel: { color: colors.textDim, fontWeight: '600' },
  tabLabelActive: { color: colors.text },
  tabMark: { width: 18, height: 3, borderRadius: 2, backgroundColor: 'transparent' },
  tabMarkActive: { backgroundColor: colors.accent },
});
