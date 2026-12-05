import { Button } from '../components/ui/Button';
import { ConfigApplyStatus } from '../components/ui/ConfigApplyStatus';
import { For, Show, createEffect, createSignal, onCleanup, type Component } from 'solid-js';
import { t } from '../i18n';
import { appStatus, componentAvailable, reloadStatus } from '../state/config';
import { changeVoiceSession, type AppConfig } from '../api/client';
import { createConfigTab } from '../state/configTab';
import { TabShell } from '../components/layout/TabShell';
import { PageHeader } from '../components/ui/PageHeader';
import { TextInput } from '../components/ui/FormField';
import { Switch } from '../components/ui/Switch';
import { Banner } from '../components/ui/Banner';
import { SavePanel } from '../components/ui/SavePanel';
import { SkillsLabAccount } from '../components/system/SkillsLabAccount';

type ServiceForm = Pick<
  AppConfig,
  'scheduler_enabled' | 'time_sync_enabled' | 'mcp_server_enabled' | 'xiaozhi_enabled' | 'xiaozhi_wake_enabled' | 'xiaozhi_ota_url'
>;
const entries = [
  { key: 'xiaozhi_enabled', label: 'serviceXiaozhi', component: 'xiaozhi' },
  { key: 'scheduler_enabled', label: 'serviceScheduler', component: 'scheduler' },
  { key: 'time_sync_enabled', label: 'serviceTimeSync', component: 'time_sync' },
  { key: 'mcp_server_enabled', label: 'serviceMcpServer', component: 'mcp_server' },
] as const;

export const ServicesPage: Component<{ onRestartRequest: () => void }> = (props) => {
  const tab = createConfigTab<ServiceForm>({
    tab: 'services',
    groups: ['services'],
    toForm: (config) => ({
      xiaozhi_enabled: config.xiaozhi_enabled ?? 'false',
      xiaozhi_wake_enabled: config.xiaozhi_wake_enabled ?? 'false',
      xiaozhi_ota_url: config.xiaozhi_ota_url ?? '',
      scheduler_enabled: config.scheduler_enabled ?? 'true',
      time_sync_enabled: config.time_sync_enabled ?? 'true',
      mcp_server_enabled: config.mcp_server_enabled ?? 'true',
    }),
    fromForm: (form) => ({ ...form, xiaozhi_ota_url: form.xiaozhi_ota_url.trim() }),
  });
  const [voiceError, setVoiceError] = createSignal('');
  const control = async (action: 'start' | 'end') => {
    setVoiceError('');
    try {
      await changeVoiceSession(action);
      await reloadStatus();
    } catch (err) {
      setVoiceError(err instanceof Error ? err.message : String(err));
    }
  };
  const voice = () => appStatus()?.xiaozhi;
  createEffect(() => {
    if (!componentAvailable('xiaozhi') || tab.form.xiaozhi_enabled !== 'true') return;
    void reloadStatus().catch(() => undefined);
    const timer = window.setInterval(() => void reloadStatus().catch(() => undefined), 2000);
    onCleanup(() => window.clearInterval(timer));
  });
  const save = async () => {
    await tab.save();
  };
  return (
    <TabShell>
      <PageHeader
        title={t('navServices') as string}
        description={t('servicesDescription') as string}
      />
      <Show when={tab.error()}>
        <div class="page-inset pt-4">
          <Banner kind="error" message={tab.error() ?? undefined} />
        </div>
      </Show>
      <div class="page-section space-y-5">
        <For each={entries}>
          {(entry) => (
            <Switch
              label={t(entry.label) as string}
              hint={
                !componentAvailable(entry.component)
                  ? (t('configNotCompiled') as string)
                  : entry.key === 'mcp_server_enabled'
                    ? (t('serviceMcpHint') as string)
                    : undefined
              }
              disabled={!componentAvailable(entry.component)}
              checked={componentAvailable(entry.component) && tab.form[entry.key] === 'true'}
              onChange={(value) => tab.setForm(entry.key, value ? 'true' : 'false')}
            />
          )}
        </For>
        <Show when={componentAvailable('xiaozhi') && tab.form.xiaozhi_enabled === 'true'}>
          <Show when={voice()?.wake_active !== undefined}>
            <Switch label={t('serviceXiaozhiWake')} hint={t('serviceXiaozhiWakeHint')}
              checked={tab.form.xiaozhi_wake_enabled === 'true'}
              onChange={(checked) => tab.setForm('xiaozhi_wake_enabled', checked ? 'true' : 'false')} />
          </Show>
          <TextInput label={t('serviceXiaozhiUrl')} value={tab.form.xiaozhi_ota_url}
            onInput={(event) => tab.setForm('xiaozhi_ota_url', event.currentTarget.value)} />
          <Show when={voice()}>{(status) => (
            <div aria-live="polite" class="space-y-2">
              <p>{t('serviceXiaozhiState')} · {status().state}{status().error !== 'ESP_OK' && ' · ' + status().error}</p>
              <Show when={status().wake_active}><p>{t('serviceXiaozhiWakeActive')}</p></Show>
              <Show when={status().wake_error}>
                <Banner kind="error" message={t('serviceXiaozhiWake') + ' · ' + status().wake_error} />
              </Show>
              <Show when={status().transport_error}><p class="break-words">{status().transport_error}</p></Show>
              <Show when={status().state !== 'disabled'}>
                <div class="flex gap-2">
                  <Button variant="secondary" onClick={() => void control('start')}>{t('serviceVoiceStart')}</Button>
                  <Button variant="secondary" onClick={() => void control('end')}>{t('serviceVoiceEnd')}</Button>
                </div>
              </Show>
              <Show when={voiceError()}><Banner kind="error" message={voiceError()} /></Show>
              <Show when={status().activation_code}>
                <p>{t('serviceXiaozhiCode')} <strong>{status().activation_code}</strong></p>
              </Show>
            </div>
          )}</Show>
        </Show>
        <SkillsLabAccount />
      </div>
      <SavePanel
        dirty={tab.dirty()}
        saving={tab.saving()}
        onSave={() => save().catch(() => undefined)}
        onDiscard={tab.discard}
        note={t('configAutoApply') as string}
      />
      <ConfigApplyStatus groups={['services']} />
      <Show when={tab.error()}>
        <div class="page-inset pb-4">
          <Button variant="secondary" onClick={() => void tab.reload()}>
            {t('configReloadDraft')}
          </Button>
        </div>
      </Show>
    </TabShell>
  );
};
