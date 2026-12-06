import { useMemo, useState } from 'react';
import {
  ActivityIndicator,
  Alert,
  FlatList,
  Pressable,
  RefreshControl,
  StyleSheet,
  Text,
  View,
} from 'react-native';

import { partialFraction } from '../device/download';
import { useConnection, useDownloads, useLibrary, useStores } from '../store/AppStore';
import { sortedEntries } from '../store/library';
import type { LibraryEntry } from '../store/library';
import { Banner } from '../ui/components';
import { ClipThumb } from '../ui/ClipThumb';
import { ConnectionPill } from '../ui/ConnectionPill';
import { describeError } from '../ui/messages';
import { colors, formatBytes, radius, space, type } from '../ui/theme';
import { clockTime, dayLabel, shortWhen } from '../ui/when';

/** Presses more than this far apart start a new session in the list. */
const SESSION_GAP_MS = 30 * 60 * 1000;

type Item =
  | { kind: 'header'; key: string; title: string; sub: string }
  | { kind: 'row'; key: string; entries: LibraryEntry[] };

/** Newest first, grouped into sessions, two clips per row. */
function buildItems(entries: LibraryEntry[]): Item[] {
  const sessions: LibraryEntry[][] = [];
  for (const e of entries) {
    const last = sessions[sessions.length - 1];
    const prev = last?.[last.length - 1];
    if (prev && prev.timeMs - e.timeMs < SESSION_GAP_MS) last.push(e);
    else sessions.push([e]);
  }

  const items: Item[] = [];
  for (const s of sessions) {
    const first = s[s.length - 1]; // oldest press in the session
    const title = first.timeMs
      ? `${dayLabel(first.timeMs)} · ${first.timeSource === 'before' ? 'before ' : ''}${clockTime(first.timeMs)}`
      : 'Time unknown';
    const sub = `${s.length} ${s.length === 1 ? 'shot' : 'shots'}`;
    items.push({ kind: 'header', key: `h-${s[0].key}`, title, sub });
    for (let i = 0; i < s.length; i += 2) {
      items.push({ kind: 'row', key: `r-${s[i].key}`, entries: s.slice(i, i + 2) });
    }
  }
  return items;
}

export function GalleryScreen({
  onOpenClip,
  onOpenHat,
}: {
  onOpenClip: (key: string, keys: string[]) => void;
  onOpenHat: () => void;
}) {
  const { connection, library, downloads } = useStores();
  const conn = useConnection();
  const lib = useLibrary();
  const jobs = useDownloads();
  const [refreshing, setRefreshing] = useState(false);
  const [refreshError, setRefreshError] = useState<string | null>(null);

  const entries = useMemo(() => sortedEntries(lib), [lib]);
  const items = useMemo(() => buildItems(entries), [entries]);
  const keys = useMemo(() => entries.map((e) => e.key), [entries]);

  const connected = conn.phase === 'connected';
  const onPhone = entries.filter((e) => e.local).length;
  const toFetch = entries.filter((e) => !e.local && e.onHat);
  const notQueued = toFetch.filter((e) => !jobs[e.key] || jobs[e.key].state === 'failed');
  const inFlight = Object.values(jobs).filter((j) => j.state !== 'failed').length;

  async function refresh() {
    setRefreshing(true);
    try {
      await connection.refreshList();
      setRefreshError(null);
    } catch (e) {
      setRefreshError(describeError(e));
    } finally {
      setRefreshing(false);
    }
  }

  async function deleteFromHat(e: LibraryEntry) {
    try {
      await connection.client.deleteClip(e.meta.id);
      library.markOffHat(e.key);
    } catch (err) {
      Alert.alert("Couldn't delete it from the hat", describeError(err));
    }
  }

  function options(e: LibraryEntry) {
    const removeLocal = () => {
      if (e.onHat) library.removeLocal(e.key);
      else
        Alert.alert('Remove this clip?', 'It is no longer on the hat, so it will be gone for good.', [
          { text: 'Cancel', style: 'cancel' },
          { text: 'Remove', style: 'destructive', onPress: () => library.removeLocal(e.key) },
        ]);
    };
    Alert.alert(`Shot ${shortWhen(e)}`, undefined, [
      ...(e.local ? [{ text: 'Remove from this phone', onPress: removeLocal }] : []),
      ...(e.onHat && connected
        ? [
            {
              text: 'Delete from the hat',
              style: 'destructive' as const,
              onPress: () =>
                Alert.alert(
                  'Delete this clip from the hat?',
                  e.local ? 'The copy on this phone stays.' : 'It is not on this phone, so it will be gone.',
                  [
                    { text: 'Cancel', style: 'cancel' },
                    { text: 'Delete', style: 'destructive', onPress: () => void deleteFromHat(e) },
                  ]
                ),
            },
          ]
        : []),
      { text: 'Cancel', style: 'cancel' as const },
    ]);
  }

  // A plain render function, not a component: defining a component in here
  // would remount every thumbnail on each progress update.
  function renderTile(e: LibraryEntry) {
    const job = jobs[e.key];
    const active = job?.state === 'active';
    const queued = job?.state === 'queued';
    const failed = job?.state === 'failed';
    const resume = !e.local && !job ? partialFraction(e.meta) : 0;
    const bar = active || queued ? job.fraction : failed ? job.fraction : resume;

    let state: string;
    let stateColor: string = colors.textDim;
    if (e.local) {
      state = 'Ready to play';
      stateColor = colors.good;
    } else if (active) {
      state = `Downloading ${Math.round(job.fraction * 100)}%`;
      stateColor = colors.accent;
    } else if (queued) {
      state = 'Waiting to download';
      stateColor = colors.accent;
    } else if (failed && job.retryOnConnect) {
      state = 'Paused · resumes when the hat is back';
      stateColor = colors.warn;
    } else if (failed) {
      state = 'Download stopped · tap to retry';
      stateColor = colors.bad;
    } else if (!connected) {
      state = 'On the hat · connect to download';
    } else if (resume > 0) {
      state = `On the hat · tap to resume (${Math.round(resume * 100)}%)`;
    } else {
      state = `On the hat · ${formatBytes(e.meta.bytes)}`;
    }

    return (
      <Pressable
        key={e.key}
        style={({ pressed }) => [styles.tile, pressed && { opacity: 0.8 }]}
        onPress={() => {
          if (e.local) onOpenClip(e.key, keys);
          else if (!active && !queued) downloads.enqueue(e.key);
        }}
        onLongPress={() => options(e)}
        accessibilityLabel={`Shot ${shortWhen(e)}, ${state}`}
      >
        <View>
          <ClipThumb client={conn.client} meta={e.meta} durationMs={e.meta.duration_ms} style={styles.thumb} />
          <View style={styles.timeChip}>
            <Text style={styles.timeText}>{shortWhen(e)}</Text>
          </View>
          {e.local ? (
            <View style={styles.readyDot} />
          ) : active || queued ? null : (
            <View style={styles.dlBadge}>
              <Text style={styles.dlGlyph}>↓</Text>
            </View>
          )}
          {!e.local && bar > 0 ? (
            <View style={styles.thumbTrack}>
              <View style={[styles.thumbFill, { width: `${Math.round(bar * 100)}%` }]} />
            </View>
          ) : null}
        </View>
        <Text style={[styles.state, { color: stateColor }]} numberOfLines={1}>
          {state}
        </Text>
        {failed && !job.retryOnConnect && job.error ? (
          <Text style={styles.err} numberOfLines={3}>
            {job.error}
          </Text>
        ) : null}
      </Pressable>
    );
  }

  const listError = connected && conn.listError ? describeError(conn.listError) : null;
  const shownError = refreshError ?? listError;

  return (
    <View style={styles.container}>
      <View style={styles.header}>
        <View style={{ flex: 1, gap: 6 }}>
          <ConnectionPill onPress={onOpenHat} />
          <Text style={type.title}>Clips</Text>
          <Text style={type.dim}>
            {entries.length === 0
              ? 'Nothing saved yet'
              : `${entries.length} ${entries.length === 1 ? 'shot' : 'shots'} · ${onPhone} on this phone`}
          </Text>
        </View>
        {inFlight > 0 ? (
          <Pressable
            onPress={() => downloads.cancelQueued()}
            style={({ pressed }) => [styles.allBtn, pressed && { opacity: 0.75 }]}
          >
            <ActivityIndicator size="small" color={colors.text} />
            <Text style={styles.allText}>{inFlight > 1 ? `${inFlight} left · Stop` : 'Downloading'}</Text>
          </Pressable>
        ) : notQueued.length > 0 && connected ? (
          <Pressable
            onPress={() => downloads.enqueueAll(notQueued.map((e) => e.key))}
            style={({ pressed }) => [styles.allBtn, pressed && { opacity: 0.75 }]}
          >
            <Text style={styles.allText}>{`Download all (${notQueued.length})`}</Text>
          </Pressable>
        ) : null}
      </View>

      {shownError ? (
        <View style={{ marginHorizontal: space.md, marginBottom: space.sm }}>
          <Banner tone="bad">{shownError}</Banner>
        </View>
      ) : null}

      <FlatList
        data={items}
        keyExtractor={(it) => it.key}
        contentContainerStyle={styles.list}
        refreshControl={<RefreshControl refreshing={refreshing} onRefresh={refresh} tintColor={colors.textDim} />}
        ListEmptyComponent={
          <View style={styles.empty}>
            <Text style={type.heading}>No shots saved yet</Text>
            <Text style={type.dim}>
              {connected
                ? 'Press the button on the hat right after a shot. It keeps the last 60 seconds of play, and the shot shows up here on its own.'
                : 'Connect to your hat from the Hat tab. Shots you save show up here, and stay on this phone once downloaded.'}
            </Text>
          </View>
        }
        renderItem={({ item }) =>
          item.kind === 'header' ? (
            <View style={styles.section}>
              <Text style={styles.sectionTitle}>{item.title}</Text>
              <Text style={type.dim}>{item.sub}</Text>
            </View>
          ) : (
            <View style={styles.row}>
              {item.entries.map(renderTile)}
              {item.entries.length === 1 ? <View style={styles.tileSpacer} /> : null}
            </View>
          )
        }
      />
    </View>
  );
}

const styles = StyleSheet.create({
  container: { flex: 1 },
  header: {
    flexDirection: 'row',
    alignItems: 'flex-end',
    gap: space.sm,
    paddingHorizontal: space.md,
    paddingTop: space.lg,
    paddingBottom: space.sm,
  },
  allBtn: {
    flexDirection: 'row',
    alignItems: 'center',
    gap: 6,
    backgroundColor: colors.surfaceAlt,
    borderColor: colors.border,
    borderWidth: StyleSheet.hairlineWidth,
    borderRadius: 999,
    paddingHorizontal: 12,
    paddingVertical: 7,
  },
  allText: { color: colors.text, fontSize: 13, fontWeight: '600' },
  list: { paddingHorizontal: space.md, paddingBottom: space.xl, gap: space.md },
  section: { flexDirection: 'row', alignItems: 'baseline', justifyContent: 'space-between', marginTop: space.sm },
  sectionTitle: { color: colors.text, fontSize: 15, fontWeight: '700' },
  row: { flexDirection: 'row', gap: space.sm + 4 },
  tile: { flex: 1, gap: 6 },
  tileSpacer: { flex: 1 },
  // 16:9 to match the hat's 1280x720 recordings; older 640x480 thumbnails are cropped slightly.
  thumb: { width: '100%', aspectRatio: 16 / 9, borderRadius: radius.md },
  timeChip: {
    position: 'absolute',
    left: 6,
    top: 6,
    backgroundColor: 'rgba(0,0,0,0.62)',
    borderRadius: 6,
    paddingHorizontal: 7,
    paddingVertical: 2,
  },
  timeText: { color: '#fff', fontSize: 13, fontWeight: '700', fontVariant: ['tabular-nums'] },
  readyDot: {
    position: 'absolute',
    right: 8,
    top: 8,
    width: 10,
    height: 10,
    borderRadius: 5,
    backgroundColor: colors.good,
    borderWidth: 2,
    borderColor: 'rgba(0,0,0,0.5)',
  },
  dlBadge: {
    position: 'absolute',
    right: 6,
    top: 6,
    width: 24,
    height: 24,
    borderRadius: 12,
    backgroundColor: 'rgba(0,0,0,0.62)',
    alignItems: 'center',
    justifyContent: 'center',
  },
  dlGlyph: { color: '#fff', fontSize: 14, fontWeight: '700', marginTop: -1 },
  thumbTrack: {
    position: 'absolute',
    left: 0,
    right: 0,
    bottom: 0,
    height: 4,
    backgroundColor: 'rgba(0,0,0,0.5)',
  },
  thumbFill: { height: 4, backgroundColor: colors.accent },
  state: { fontSize: 12.5 },
  err: { color: colors.bad, fontSize: 12 },
  empty: { paddingVertical: space.lg, gap: space.sm },
});
