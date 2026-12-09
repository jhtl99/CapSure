import { useMemo, useState } from 'react';
import {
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
import { Banner, Button, Progress } from '../ui/components';
import { ClipThumb } from '../ui/ClipThumb';
import { describeError } from '../ui/messages';
import { radius, space } from '../ui/theme';
import { themedStyles, useTheme } from '../ui/ThemeProvider';
import { clockTime, dayLabel, longWhen, shortWhen } from '../ui/when';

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
  phoneOnly,
  onFilterChange,
  onOpenClip,
  onOpenSettings,
}: {
  phoneOnly: boolean;
  onFilterChange: (phoneOnly: boolean) => void;
  onOpenClip: (key: string, keys: string[]) => void;
  onOpenSettings: () => void;
}) {
  const styles = useStyles();
  const { type, colors } = useTheme();
  const { connection, library, downloads } = useStores();
  const conn = useConnection();
  const lib = useLibrary();
  const jobs = useDownloads();
  const [refreshing, setRefreshing] = useState(false);
  const [refreshError, setRefreshError] = useState<string | null>(null);

  const entries = useMemo(() => sortedEntries(lib), [lib]);
  const phoneEntries = useMemo(() => entries.filter((e) => e.local), [entries]);
  const visible = phoneOnly ? phoneEntries : entries;
  const featured = visible[0];
  const items = useMemo(() => buildItems(visible.slice(1)), [visible]);
  const keys = useMemo(() => visible.map((e) => e.key), [visible]);

  const connected = conn.phase === 'connected';
  const connectionLabel = connected ? 'Hat connected' : conn.phase === 'lost' ? 'Reconnecting…' : 'Connect hat';
  const available = entries.filter((e) => !e.local && e.onHat && (!jobs[e.key] || jobs[e.key].state === 'failed'));
  const relevantJobs = Object.values(jobs).filter((job) => lib[job.key]?.onHat && !lib[job.key]?.local);
  const activeJob = relevantJobs.find((job) => job.state === 'active');
  const stoppedJob = relevantJobs.find((job) => job.state === 'failed');
  const shownJob = activeJob ?? stoppedJob;
  const waitingCount = relevantJobs.filter((job) =>
    job.key !== shownJob?.key && (job.state === 'queued' || job.retryOnConnect)
  ).length;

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

  function renderClip(e: LibraryEntry, hero = false) {
    const job = jobs[e.key];
    const active = job?.state === 'active';
    const queued = job?.state === 'queued';
    const fraction = e.local ? 0 : (job?.fraction ?? partialFraction(e.meta));
    const canManage = e.local || (e.onHat && connected && !active && !queued);
    const location = e.local ? 'On this phone' : 'On the hat';
    const action = e.local ? 'Play'
      : active ? 'Downloading'
      : queued ? 'Queued'
      : !connected ? 'Connect to download'
      : fraction > 0 ? 'Resume'
      : job?.state === 'failed' ? 'Retry' : 'Download';

    function open() {
      if (e.local) onOpenClip(e.key, keys);
      else if (!connected) onOpenSettings();
      else downloads.enqueue(e.key);
    }

    return (
      <View key={e.key} style={[styles.clip, hero ? styles.featured : styles.tile]}>
        <Pressable
          onPress={open}
          disabled={active || queued}
          onLongPress={canManage ? () => options(e) : undefined}
          accessibilityRole="button"
          accessibilityLabel={`${action} shot, ${longWhen(e)}`}
        >
          <ClipThumb
            client={conn.client}
            meta={e.meta}
            durationMs={e.meta.duration_ms}
            style={hero ? styles.heroThumb : styles.tileThumb}
          />
        </Pressable>
        <View style={[styles.clipDetails, hero && styles.heroDetails]}>
          <View style={styles.clipInfo}>
            <Text style={styles.clipTitle}>{hero && !phoneOnly ? 'Latest shot' : longWhen(e)}</Text>
            {hero && !phoneOnly ? <Text style={type.dim}>{longWhen(e)}</Text> : null}
            <Text style={type.dim}>{location}</Text>
          </View>
          <View style={styles.clipActions}>
            {hero ? (
              <Button title={action} onPress={open} disabled={active || queued} compact />
            ) : (
              <Pressable onPress={open} disabled={active || queued} accessibilityRole="button" style={styles.link}>
                <Text style={active || queued ? type.dim : styles.linkText}>{action}</Text>
              </Pressable>
            )}
            {canManage ? (
              <Pressable
                onPress={() => options(e)}
                accessibilityRole="button"
                accessibilityLabel={`Options for shot ${shortWhen(e)}`}
                style={styles.menu}
              >
                <Text style={styles.menuText}>⋯</Text>
              </Pressable>
            ) : null}
          </View>
        </View>
      </View>
    );
  }

  const listError = connected && conn.listError ? describeError(conn.listError) : null;
  const shownError = refreshError ?? listError;
  const paused = shownJob?.state === 'failed';
  const waitingForHat = paused && !connected;
  const percent = shownJob ? Math.round(shownJob.fraction * 100) : 0;

  return (
    <FlatList
      data={items}
      keyExtractor={(it) => it.key}
      contentContainerStyle={styles.list}
      refreshControl={
        <RefreshControl refreshing={refreshing} onRefresh={refresh} tintColor={colors.textDim} colors={[colors.accent]} />
      }
      ListHeaderComponent={
        <View style={styles.header}>
          <View style={styles.heading}>
            <Text style={type.title} accessibilityRole="header">Clips</Text>
            <Pressable onPress={onOpenSettings} accessibilityRole="button" style={styles.link}>
              <Text style={type.dim}>{connectionLabel} ›</Text>
            </Pressable>
          </View>
          <Text style={type.dim}>
            {entries.length === 0
              ? 'Nothing saved yet'
              : `${entries.length} ${entries.length === 1 ? 'shot' : 'shots'} · ${phoneEntries.length} on this phone`}
          </Text>

          {shownJob ? (
            <View style={[styles.queue, paused && styles.pausedQueue]}>
              <View style={styles.queueRow}>
                <Text style={styles.queueTitle}>
                  {waitingForHat ? 'Waiting for the hat'
                    : paused ? 'Download stopped'
                    : `Downloading ${shortWhen(lib[shownJob.key])} shot`}
                </Text>
                <Text style={styles.linkText}>{percent}%</Text>
              </View>
              <Progress fraction={shownJob.fraction} />
              {paused && shownJob.error && !waitingForHat ? <Text style={type.dim}>{shownJob.error}</Text> : null}
              <View style={styles.queueRow}>
                <Text style={[type.dim, styles.queueTitle]}>
                  {waitingForHat
                    ? shownJob.retryOnConnect ? 'Reconnect to resume' : 'Connect to retry'
                    : paused ? (percent > 0 ? `Stopped at ${percent}%` : 'Ready to retry')
                    : waitingCount ? `${waitingCount} waiting` : 'Saving to this phone'}
                </Text>
                {paused ? (
                  <Pressable
                    accessibilityRole="button"
                    onPress={() => waitingForHat ? onOpenSettings() : downloads.enqueue(shownJob.key)}
                    style={styles.link}
                  >
                    <Text style={styles.linkText}>{waitingForHat ? 'Open Settings' : percent > 0 ? 'Resume' : 'Retry'}</Text>
                  </Pressable>
                ) : waitingCount ? (
                  <Pressable accessibilityRole="button" onPress={() => downloads.cancelQueued()} style={styles.link}>
                    <Text style={styles.linkText}>Clear waiting downloads</Text>
                  </Pressable>
                ) : null}
              </View>
            </View>
          ) : null}

          <View style={styles.filters}>
            {[false, true].map((onlyLocal) => (
              <Pressable
                key={String(onlyLocal)}
                accessibilityRole="button"
                accessibilityState={{ selected: phoneOnly === onlyLocal }}
                onPress={() => onFilterChange(onlyLocal)}
                style={[styles.filter, phoneOnly === onlyLocal && styles.filterActive]}
              >
                <Text style={[styles.filterText, phoneOnly === onlyLocal && styles.filterTextActive]}>
                  {onlyLocal ? 'On this phone' : 'All shots'}
                </Text>
              </Pressable>
            ))}
            {!phoneOnly && connected && available.length > 0 && !activeJob ? (
              <Pressable
                onPress={() => downloads.enqueueAll(available.map((e) => e.key))}
                accessibilityRole="button"
                style={styles.bulkAction}
              >
                <Text style={styles.linkText}>Download all</Text>
              </Pressable>
            ) : null}
          </View>

          {shownError ? <Banner tone="bad">{shownError}</Banner> : null}
          {featured ? renderClip(featured, true) : (
            <View style={styles.empty}>
              <Text style={type.heading}>{phoneOnly ? 'No downloaded clips yet' : 'No shots saved yet'}</Text>
              <Text style={type.dim}>
                {phoneOnly
                  ? 'Download a clip to play it here when the hat is away.'
                  : connected
                    ? 'Press the button on the hat after a shot to save the previous 60 seconds.'
                    : 'Connect your hat in Settings to see the shots you saved.'}
              </Text>
            </View>
          )}
        </View>
      }
      renderItem={({ item }) =>
        item.kind === 'header' ? (
          <View style={styles.section}>
            <Text style={styles.clipTitle} accessibilityRole="header">{item.title}</Text>
            <Text style={type.dim}>{item.sub}</Text>
          </View>
        ) : (
          <View style={styles.row}>
            {item.entries.map((entry) => renderClip(entry))}
            {item.entries.length === 1 ? <View style={styles.tile} /> : null}
          </View>
        )
      }
    />
  );
}

const useStyles = themedStyles((colors) => StyleSheet.create({
  list: { paddingHorizontal: space.md, paddingTop: space.lg, paddingBottom: space.xl, gap: space.sm },
  header: { gap: space.sm },
  heading: { flexDirection: 'row', alignItems: 'baseline', justifyContent: 'space-between', gap: space.sm, flexWrap: 'wrap' },
  queue: { backgroundColor: colors.surfaceAlt, borderLeftWidth: 3, borderLeftColor: colors.accent, paddingHorizontal: space.sm, paddingVertical: space.sm, gap: space.xs },
  pausedQueue: { borderLeftColor: colors.warn },
  queueRow: { flexDirection: 'row', alignItems: 'center', justifyContent: 'space-between', gap: space.sm, flexWrap: 'wrap' },
  queueTitle: { color: colors.text, flexShrink: 1, fontSize: 14, fontWeight: '600' },
  filters: { borderBottomWidth: StyleSheet.hairlineWidth, borderBottomColor: colors.border, flexDirection: 'row', flexWrap: 'wrap', gap: space.md },
  filter: { justifyContent: 'center', minHeight: 42, borderBottomWidth: 2, borderBottomColor: 'transparent' },
  filterActive: { borderBottomColor: colors.accent },
  filterText: { color: colors.textDim, fontSize: 13, fontWeight: '600' },
  filterTextActive: { color: colors.text },
  bulkAction: { marginLeft: 'auto', minHeight: 42, justifyContent: 'center' },
  link: { minHeight: 36, justifyContent: 'center' },
  linkText: { color: colors.accent, fontSize: 13, fontWeight: '600' },
  section: { flexDirection: 'row', alignItems: 'baseline', justifyContent: 'space-between', marginTop: space.sm },
  row: { flexDirection: 'row', gap: space.sm },
  clip: { borderRadius: radius.md, borderWidth: 1, borderColor: colors.border, backgroundColor: colors.surface, overflow: 'hidden' },
  featured: { alignSelf: 'stretch' },
  tile: { flex: 1 },
  heroThumb: { width: '100%', aspectRatio: 2.28, borderRadius: 0 },
  tileThumb: { width: '100%', aspectRatio: 16 / 9, borderRadius: 0 },
  clipDetails: { paddingHorizontal: space.sm, paddingTop: space.sm },
  heroDetails: { flexDirection: 'row', flexWrap: 'wrap', alignItems: 'center', justifyContent: 'space-between', gap: space.xs, paddingBottom: space.sm },
  clipInfo: { flexShrink: 1, gap: 2 },
  clipTitle: { color: colors.text, fontSize: 14, fontWeight: '600' },
  clipActions: { flexDirection: 'row', alignItems: 'center', justifyContent: 'space-between', flexShrink: 1 },
  menu: { minWidth: 34, minHeight: 40, alignItems: 'center', justifyContent: 'center' },
  menuText: { color: colors.textDim, fontSize: 20, fontWeight: '600' },
  empty: { paddingVertical: space.lg, gap: space.sm },
}));
