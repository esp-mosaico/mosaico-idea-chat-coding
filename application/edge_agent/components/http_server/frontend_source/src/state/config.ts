import { batch, createSignal } from 'solid-js';
import { createStore, reconcile } from 'solid-js/store';
import {
  fetchConfigGroups,
  fetchConfigOperation,
  ApiError,
  COMPONENT_FIELDS,
  GROUP_FIELDS,
  SECRET_CONFIG_FIELDS,
  type ConfigComponent,
  type ConfigComponentStatus,
  type ConfigMeta,
  type ConfigOperation,
  fetchStatus,
  saveConfigPatch,
  type AppConfig,
  type ConfigGroup,
  type StatusInfo,
} from '../api/client';

import { t, tf } from '../i18n';
import { pushToast } from './toast';

/* ── Runtime status ─────────────────────────────────────────────────── */

const [status, setStatus] = createSignal<StatusInfo | null>(null);
export const appStatus = status;

const [connected, setConnected] = createSignal(false);
const [generation, setGeneration] = createSignal(0);
const [configError, setConfigError] = createSignal(false);
export const deviceConnected = connected;
export const configGeneration = generation;
export const configSyncError = configError;
const [providers, setProviders] = createSignal<Record<string, ConfigComponentStatus>>({});
export const appConfigProviders = providers;
export const componentAvailable = (id: string) => providers()[id]?.available ?? false;
const [applying, setApplying] = createSignal(false);
export const configApplying = applying;
const [wifiApplying, setWifiApplying] = createSignal(false);
export const wifiConnecting = wifiApplying;

export function wifiErrorMessage(error: string) {
  switch (error) {
    case 'ESP_ERR_WIFI_PASSWORD': return t('wifiAuthFailed');
    case 'ESP_ERR_WIFI_SSID': return t('wifiNotFound');
    case 'ESP_ERR_TIMEOUT': return t('wifiTimeout');
    default: return error;
  }
}
function updateProviders(meta: ConfigMeta) {
  if (!meta || !Array.isArray(meta.providers)) throw new Error(t('configSyncFailed'));
  setProviders((previous) => ({ ...previous, ...Object.fromEntries(meta.providers.map((item) => [item.id, item])) }));
}
let statusRequest: Promise<StatusInfo> | undefined;
const DISCONNECT_FAILURE_THRESHOLD = 3;
let consecutiveStatusFailures = 0;

export function reloadStatus(): Promise<StatusInfo> {
  if (statusRequest) return statusRequest;
  statusRequest = fetchStatus(AbortSignal.timeout(4000))
    .then((next) => {
      consecutiveStatusFailures = 0;
      const restarted = status() !== null && status()!.boot_id !== next.boot_id;
      batch(() => {
        setStatus(next);
        setConnected(true);
        if (restarted) invalidateConfig();
      });
      if (restarted) pushToast(t('deviceRestarted'), 'info', 8000);
      // Confirm a late lease against the saved revision without overwriting a newer draft or operation.
      const pendingWifi = providers().wifi;
      if (next.wifi_connected && pendingWifi?.retrying && !wifiApplying()) {
        void fetchConfigGroups(['wifi']).then(({ _meta }) => {
          const live = _meta.providers.find(item => item.id === 'wifi');
          if (providers().wifi === pendingWifi && live?.revision === pendingWifi.revision && live.state === 'applied') {
            updateProviders(_meta);
          }
        }).catch(() => undefined);
      }
      return next;
    })
    .catch((err) => {
      consecutiveStatusFailures += 1;
      if (status() === null || consecutiveStatusFailures >= DISCONNECT_FAILURE_THRESHOLD) {
        setConnected(false);
      }
      throw err;
    })
    .finally(() => {
      statusRequest = undefined;
    });
  return statusRequest;
}

// Remount page state and reject responses belonging to an earlier device lifetime.
export function invalidateConfig() {
  batch(() => {
    pending.clear();
    setConfigStore(reconcile({}));
    setLoadedGroups(new Set<ConfigGroup>());
    setConfigError(false);
    setProviders({});
    setWifiApplying(false);
    setGeneration((value) => value + 1);
  });
}

/* ── Partial configuration cache ────────────────────────────────────── */

const [configStore, setConfigStore] = createStore<Partial<AppConfig>>({});
const [loadedGroups, setLoadedGroups] = createSignal(new Set<ConfigGroup>());
const pending = new Map<ConfigGroup, Promise<void>>();

export const appConfig = () => configStore;

export function isGroupLoaded(group: ConfigGroup) {
  return loadedGroups().has(group);
}

/** Load the requested groups if they are not already cached. Concurrent
 * callers share a single in-flight fetch per group. */
export async function ensureConfigGroups(groups: ConfigGroup[]): Promise<void> {
  const missing = Array.from(new Set(groups.filter((group) => !loadedGroups().has(group))));
  if (missing.length === 0) return;

  const toFetch = missing.filter((group) => !pending.has(group));

  if (toFetch.length > 0) {
    const task = reloadConfigGroups(toFetch).finally(() => {
      for (const group of toFetch) {
        if (pending.get(group) === task) pending.delete(group);
      }
    });
    for (const group of toFetch) pending.set(group, task);
  }

  await Promise.all(missing.map((group) => pending.get(group)).filter(Boolean) as Promise<void>[]);
}

/** Force-reload a set of groups, bypassing the cache. */
export async function reloadConfigGroups(groups: ConfigGroup[]): Promise<void> {
  if (groups.length === 0) return;
  const version = generation();
  let data = await fetchConfigGroups(groups);
  // A portal can be recreated on another interface, with no access to the previous page's storage.
  if (version === generation() && data._meta.pending_operation_id && groups.includes('wifi')) {
    setWifiApplying(true);
    try {
      try {
        await waitForOperation(data._meta.pending_operation_id, version);
      } catch (error) {
        // A newer submission replaces the previous operation. Read authoritative values below.
        if (!(error instanceof ApiError && error.status === 404)) throw error;
      }
      data = await fetchConfigGroups(groups);
      void reloadStatus().catch(() => undefined);
    } finally {
      if (version === generation()) setWifiApplying(false);
    }
  }
  if (version !== generation()) throw new Error(t('deviceRestarted'));
  const { _meta, ...values } = data;
  updateProviders(_meta);
  setConfigStore(values as Partial<AppConfig>);
  setConfigError(false);
  setLoadedGroups((prev) => {
    const next = new Set(prev);
    groups.forEach((group) => next.add(group));
    return next;
  });
}


const CONFIG_APPLY_TIMEOUT_MS = 75000;
const CONFIG_POLL_MS = 500;
const WIFI_RECOVERY_READS = 3;
async function waitForOperation(id: number, version: number) {
  const deadline = Date.now() + CONFIG_APPLY_TIMEOUT_MS;
  while (Date.now() < deadline) {
    if (version !== generation()) throw new Error(t('deviceRestarted'));
    await new Promise((resolve) => window.setTimeout(resolve, CONFIG_POLL_MS));
    let result: ConfigOperation;
    try {
      result = await fetchConfigOperation(id);
    } catch (error) {
      // A channel change can interrupt a poll while the device continues applying.
      if (error instanceof ApiError) throw error;
      continue;
    }
    if (version !== generation()) throw new Error(t('deviceRestarted'));
    updateProviders(result._meta);
    if (result.done) return result;
  }
  throw new Error(t('configApplyTimeout'));
}

// A connection trial can fail after the first credentials have already been committed.
export class WifiSavedError extends Error {}

export async function saveConfig(patch: Partial<AppConfig>) {
  const version = generation();
  await reloadStatus();
  if (version !== generation() || configError()) throw new Error(t('configSyncFailed'));
  const components = (Object.keys(COMPONENT_FIELDS) as ConfigComponent[]).filter(
    (id) => COMPONENT_FIELDS[id].some((field) => Object.hasOwn(patch, field)),
  );
  const groups = Array.from(new Set(components.map((id) =>
    Object.keys(GROUP_FIELDS).find((group) =>
      GROUP_FIELDS[group as ConfigGroup].some((field) =>
        (COMPONENT_FIELDS[id] as readonly string[]).includes(field)),
    ) as ConfigGroup,
  )));
  await ensureConfigGroups(groups);
  const revisions: Record<string, number> = {};
  for (const id of components) {
    const status = providers()[id];
    if (!status) throw new Error(t('configSyncFailed'));
    revisions[id] = status.revision;
  }
  const wifi = components.includes('wifi');
  const station = Object.hasOwn(patch, 'wifi_ssid') || Object.hasOwn(patch, 'wifi_password');
  const previousWifi = Object.fromEntries(COMPONENT_FIELDS.wifi.map(key => [key, configStore[key]]));
  // The server masks secrets. Only their presence can be checked after a lost response.
  const savedWifi = () => {
    const current = providers().wifi;
    if (!wifi || current?.revision !== revisions.wifi! + 1) return;
    return COMPONENT_FIELDS.wifi.every(key => {
      if (!Object.hasOwn(patch, key)) return configStore[key] === previousWifi[key];
      return SECRET_CONFIG_FIELDS.includes(key)
        ? Boolean(configStore[key]) === Boolean(patch[key])
        : configStore[key] === patch[key];
    }) ? current : undefined;
  };
  setApplying(true);
  if (station) setWifiApplying(true);
  try {
    let accepted: ConfigOperation;
    try {
      accepted = await saveConfigPatch(patch, revisions);
    } catch (error) {
      if (!wifi || error instanceof ApiError || version !== generation()) throw error;
      // The response itself can be lost. Never replay a write with an uncertain outcome.
      // A channel change can interrupt both the POST and the first read.
      let refreshed = false;
      for (let attempt = 0; attempt < WIFI_RECOVERY_READS && version === generation(); ++attempt) {
        if (attempt) await new Promise(resolve => window.setTimeout(resolve, CONFIG_POLL_MS));
        try {
          await reloadConfigGroups(groups);
          refreshed = true;
          break;
        } catch (readError) {
          if (readError instanceof ApiError || !(readError instanceof TypeError || (readError as Error).name === 'TimeoutError')) break;
        }
      }
      if (version !== generation()) throw new Error(t('deviceRestarted'));
      const saved = refreshed && savedWifi();
      if (saved) {
        void reloadStatus().catch(() => undefined);
        if (saved.state === 'applied' && components.length === 1 && patch.wifi_ssid !== undefined && patch.wifi_ssid !== previousWifi.wifi_ssid) {
          return { inactive: false, requires_restart: false, unavailable: false };
        }
        throw new WifiSavedError(saved.error ? wifiErrorMessage(saved.error) : t('configApplyTimeout'));
      }
      throw new Error(t('configApplyTimeout'));
    }
    if (version !== generation()) throw new Error(t('deviceRestarted'));
    updateProviders(accepted._meta);
    const result = accepted.done ? accepted : await waitForOperation(accepted.operation_id, version);
    if (version !== generation()) throw new Error(t('deviceRestarted'));
    await reloadConfigGroups(groups);
    if (wifi) void reloadStatus().catch(() => undefined);
    if (!result.ok) {
      const reason = result.error || t('saveError');
      const failed = result._meta.providers.find(item => item.id === 'wifi' && item.state === 'failed');
      if (savedWifi()) {
        throw new WifiSavedError(wifiErrorMessage(reason));
      }
      throw new Error(failed ? tf('wifiChangeFailed', { reason: wifiErrorMessage(reason) }) : reason);
    }
    return {
      ...result,
      inactive: components.some((id) => providers()[id]?.state === 'saved'),
      requires_restart: components.some((id) => providers()[id]?.state === 'requires_restart'),
      unavailable: components.some((id) => providers()[id]?.state === 'unavailable'),
    };
  } finally {
    if (station && version === generation()) setWifiApplying(false);
    setApplying(false);
  }
}
