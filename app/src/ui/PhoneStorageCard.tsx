import { useEffect, useState } from 'react';
import { Alert, Text, View } from 'react-native';

import { clearAllPrepared, preparedCacheBytes } from '../player/prepare';
import { useDownloads, useLibrary, useStores } from '../store/AppStore';
import { Button, Card, Row } from './components';
import { formatBytes, space, type } from './theme';

/**
 * What CapSure keeps on this phone, and the buttons to clear it. Works with
 * the hat off: nothing here talks to the hat.
 */
export function PhoneStorageCard() {
  const { library, downloads } = useStores();
  const lib = useLibrary();
  const jobs = useDownloads();
  const [cacheBytes, setCacheBytes] = useState(0);
  const [note, setNote] = useState<string | null>(null);

  const entries = Object.values(lib);
  const local = entries.filter((e) => e.local);
  const clipBytes = local.reduce((n, e) => n + e.meta.bytes, 0);
  const onlyHere = local.filter((e) => !e.onHat).length;
  const downloading = Object.values(jobs).some((j) => j.state === 'active');

  // Re-measure whenever the set of clips changes (opening a clip fills the cache too,
  // which this picks up the next time the card is shown).
  useEffect(() => {
    try {
      setCacheBytes(preparedCacheBytes());
    } catch {
      setCacheBytes(0);
    }
  }, [lib]);

  function clearCache() {
    clearAllPrepared();
    setCacheBytes(0);
    setNote('Playback cache cleared. Clips unpack again the next time you open them.');
  }

  function removeAll() {
    if (downloading) {
      Alert.alert('A download is running', 'Wait for it to finish, then try again.');
      return;
    }
    const warn =
      onlyHere === 0
        ? 'Every one of them is still on the hat, so you can download them again.'
        : `${onlyHere} ${onlyHere === 1 ? 'is' : 'are'} no longer on the hat and will be gone for good.`;
    Alert.alert(`Remove ${local.length} ${local.length === 1 ? 'clip' : 'clips'} from this phone?`, warn, [
      { text: 'Cancel', style: 'cancel' },
      {
        text: 'Remove all',
        style: 'destructive',
        onPress: () => {
          downloads.cancelQueued();
          const n = library.removeAllLocal();
          clearAllPrepared();
          setCacheBytes(0);
          setNote(`Removed ${n} ${n === 1 ? 'clip' : 'clips'} from this phone.`);
        },
      },
    ]);
  }

  return (
    <Card>
      <Text style={type.heading}>This phone</Text>
      <Row label="Clips downloaded" value={`${local.length} of ${entries.length}`} />
      <Row label="Clip files" value={formatBytes(clipBytes)} />
      <Row label="Playback cache" value={formatBytes(cacheBytes)} />
      <Row label="Total" value={formatBytes(clipBytes + cacheBytes)} />
      {note ? <Text style={type.dim}>{note}</Text> : null}
      <View style={{ gap: space.sm }}>
        <Button
          title="Clear playback cache"
          variant="secondary"
          onPress={clearCache}
          disabled={cacheBytes === 0}
        />
        <Button
          title="Remove all clips from this phone"
          variant="danger"
          onPress={removeAll}
          disabled={local.length === 0}
        />
      </View>
    </Card>
  );
}
