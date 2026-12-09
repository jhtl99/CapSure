import { useEffect, useRef, useState } from 'react';
import { SafeAreaView, StatusBar, StyleSheet, Pressable, Text, View } from 'react-native';

import { AppStoreProvider, useConnection, useStores } from './src/store/AppStore';
import { GalleryScreen } from './src/screens/GalleryScreen';
import { PlayerScreen } from './src/screens/PlayerScreen';
import { SettingsScreen } from './src/screens/SettingsScreen';
import { WifiTestScreen } from './src/screens/WifiTestScreen';
import { space } from './src/ui/theme';
import { ThemeProvider, themedStyles, useTheme } from './src/ui/ThemeProvider';

type Tab = 'clips' | 'settings';

export default function App() {
  return (
    <ThemeProvider>
      <AppStoreProvider>
        <Shell />
      </AppStoreProvider>
    </ThemeProvider>
  );
}

/**
 * Two tabs that stay mounted (so each keeps its scroll position and nothing
 * reloads when you switch), with the player and the Wi-Fi test drawn on top.
 * Everything long-lived -- the connection, the clips, downloads -- is in the
 * store, so opening or closing a screen never starts or loses work.
 */
function Shell() {
  const styles = useStyles();
  const { mode } = useTheme();
  const { library } = useStores();
  const conn = useConnection();
  const [tab, setTab] = useState<Tab>(() =>
    Object.keys(library.state.get()).length ? 'clips' : 'settings'
  );
  const [phoneOnly, setPhoneOnly] = useState(false);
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

  return (
    <SafeAreaView style={styles.root}>
      <StatusBar barStyle={mode === 'dark' ? 'light-content' : 'dark-content'} />
      <View style={styles.shell}>
        <View style={styles.body}>
          <View style={[styles.page, tab !== 'clips' && styles.hidden]}>
            <GalleryScreen
              phoneOnly={phoneOnly}
              onFilterChange={setPhoneOnly}
              onOpenClip={(key, keys) => setPlayer({ key, keys })}
              onOpenSettings={() => setTab('settings')}
            />
          </View>
          <View style={[styles.page, tab !== 'settings' && styles.hidden]}>
            <SettingsScreen
              onOpenWifiTest={() => setWifiTest(true)}
              visible={tab === 'settings' && !player && !wifiTest}
            />
          </View>
        </View>
        <TabBar tab={tab} onChange={setTab} />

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

function TabBar({ tab, onChange }: { tab: Tab; onChange: (tab: Tab) => void }) {
  const styles = useStyles();
  return (
    <View style={styles.tabs} accessibilityRole="tablist">
      <TabButton label="Clips" active={tab === 'clips'} onPress={() => onChange('clips')} />
      <TabButton label="Settings" active={tab === 'settings'} onPress={() => onChange('settings')} />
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
  const styles = useStyles();
  return (
    <Pressable onPress={onPress} style={[styles.tab, active && styles.tabActive]} accessibilityRole="tab" accessibilityState={{ selected: active }}>
      <Text style={[styles.tabLabel, active && styles.tabLabelActive]}>{label}</Text>
    </Pressable>
  );
}

const useStyles = themedStyles((colors) => StyleSheet.create({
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
    paddingHorizontal: space.md,
    paddingBottom: space.xs,
  },
  tab: {
    flex: 1,
    minHeight: 46,
    alignItems: 'center',
    justifyContent: 'center',
    borderTopWidth: 2,
    borderTopColor: 'transparent',
    marginTop: -StyleSheet.hairlineWidth,
  },
  tabActive: { borderTopColor: colors.accent },
  tabLabel: { color: colors.textDim, fontSize: 14, fontWeight: '600' },
  tabLabelActive: { color: colors.text },
}));
