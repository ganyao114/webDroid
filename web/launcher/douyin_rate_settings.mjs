import { inspectSavedAppData } from './app_data.mjs';

export const douyinPackageName = 'com.ss.android.ugc.aweme';
const key = 'bitrate_manager_sp_rate_setting';
const preferenceName = `shared_prefs/${key}.xml`;
const isKevaSettings = name => name.includes(key) && name.endsWith('.blk');
const decoder = new TextDecoder();
const preferenceValue = new RegExp(`<string\\s+name\\s*=\\s*(['"])${key}\\1\\s*>([^<]*)</string>`);
const xmlEntities = { amp: '&', lt: '<', gt: '>', quot: '"', apos: "'" };

export const isDouyinRateSettingsPath = name => name === preferenceName || isKevaSettings(name);

export function usesHardwareDecoder(settings) {
  const decoder = settings?.decoder;
  // An omitted ByteVC1 setting leaves the application's default in effect.
  return decoder?.player === 0 && decoder.h264 === 1 && (decoder.bytevc1 === 1 || decoder.bytevc1 === -1);
}

export function readDouyinRateSettings() {
  return inspectSavedAppData(douyinPackageName, async entries => {
    await Promise.all([...entries.values()].map(async entry => {
      if (entry.data) entry.data = new Uint8Array(await entry.data.arrayBuffer());
    }));
    return parseDouyinRateSettings(entries);
  }, isDouyinRateSettingsPath);
}

export function parseDouyinRateSettings(entries) {
  let latest, latestWithDecoder;
  function consider(response, name, modified, storage, record = 0) {
    const result = settings(response, modified, storage);
    if (!result) return;
    Object.assign(result, { name, record });
    if (!latest || modified >= latest.modified) latest = result;
    if (result.decoder && (!latestWithDecoder || modified >= latestWithDecoder.modified)) {
      latestWithDecoder = result;
    }
  }
  const preference = entries.get(preferenceName);
  if (preference?.data) {
    const value = sharedPreference(decoder.decode(preference.data));
    if (value) consider(parseSettings(value), preferenceName, preference.modified, 'shared_prefs');
  }
  // Keva can store the same preference in an mmap-backed repository.
  for (const [name, entry] of entries) {
    if (!isKevaSettings(name) || !entry?.data) continue;
    const bytes = decoder.decode(entry.data);
    if (!bytes.includes(key)) continue;
    for (const { response, offset } of kevaJsonRecords(bytes)) {
      consider(response, name, entry.modified, 'keva', offset);
    }
  }
  return latestWithDecoder ?? latest ?? null;
}

function sharedPreference(xml) {
  // Android writes a flat map of typed elements. Decode the string in workers
  // too, where the DOM XML parser is unavailable.
  if (!/<\/map>\s*$/.test(xml)) return;
  return preferenceValue.exec(xml)?.[2].replace(/&(amp|lt|gt|quot|apos|#[0-9]+|#x[0-9a-fA-F]+);/g, (entity, name) => {
    if (Object.hasOwn(xmlEntities, name)) return xmlEntities[name];
    const cp = name[1] === 'x' ? Number.parseInt(name.slice(2), 16) : Number(name.slice(1));
    return cp > 0 && cp <= 0x10ffff ? String.fromCodePoint(cp) : entity;
  });
}

function parseSettings(value) {
  try { return JSON.parse(value); }
  catch (error) { if (!(error instanceof SyntaxError)) throw error; }
}

function* kevaJsonRecords(bytes) {
  // These files can contain multiple JSON values separated by binary Keva records.
  for (const { 0: block, index } of bytes.matchAll(/[^\x00-\x08\x0b\x0c\x0e-\x1f]+/g)) {
    const starts = /\{\s*"/g;
    for (let match; (match = starts.exec(block));) {
      let depth = 1, inString = false;
      for (let end = match.index + 1; end < block.length; ++end) {
        const char = block[end];
        if (inString) {
          if (char === '\\') ++end;
          else if (char === '"') inString = false;
        } else if (char === '"') inString = true;
        else if (char === '{') ++depth;
        else if (char === '}' && --depth === 0) {
          const response = parseSettings(block.slice(match.index, end + 1));
          if (response) {
            yield { response, offset: index + match.index };
            starts.lastIndex = end + 1;
          }
          break;
        }
      }
    }
  }
}

function settings(response, modified, storage) {
  if (response?.status_code !== 0) return null;
  const flags = response.player_type_v2;
  // Match the primitive field's initializer when Gson leaves the key unset.
  return { modified, storage, decoder: flags ? {
    player: flags.player_type, h264: flags.h264_decode_type,
    bytevc1: Object.hasOwn(flags, 'bytevc1_decode_type') ? flags.bytevc1_decode_type : -1,
  } : null };
}
