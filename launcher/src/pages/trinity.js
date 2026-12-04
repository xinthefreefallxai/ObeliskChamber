/**
 * Trinity screen adapter for ObeliskChamber's Tauri launcher.
 *
 * ObeliskChamber treats non-title screens as framed panels. The shared surface
 * detects the host id and drops its radii and soft edges to match that frame.
 *
 * ObeliskChamber change (not in Trinity's adapter): a card above the shared surface for the bundled Trinity Core code mod:
 * installed version, the bundled one, and a check for / install of the latest release (trinity.rs).
 */
import { renderTrinity } from '../trinity/trinity-ui.js';
import { api, esc, icon, refreshIcons, toast, errText } from '../util.js';
import { t } from '../i18n.js';

export async function render(view, ctx) {
  const page = renderTrinity(view, { host: 'obelisk-chamber' });
  ctx?.help?.(t('nav.trinityHelp'));   // ObeliskChamber change: fill the help box, as the other pages do
  const card = document.createElement('div');
  card.className = 'card trinity-core-card';
  page?.querySelector('.trinity-hero')?.after(card);
  let status = null, latest = null, busy = '', error = '';

  function line() {
    if (!status) return t('trinity.reading');
    if (!status.ready) return t('trinity.notReady');
    const i = status.installed;
    if (!i) return status.bundled ? t('trinity.notInstalledBundled', { version: status.bundled }) : t('trinity.notInstalled');
    const v = i.version || t('trinity.unknownVersion');
    return t(i.enabled ? 'trinity.installed' : 'trinity.installedOff', { version: v, folder: i.folder });
  }

  function newer() {
    if (!latest || !status?.ready) return false;
    if (!status.installed) return true;                 // none installed (or the player removed it): offer the latest
    const have = status.installed.version;
    if (!have) return false;                            // a hand-placed copy without plugin.json: left alone
    const p = (s) => s.split('.').map((n) => parseInt(n, 10) || 0);
    const [a, b] = [p(latest.version), p(have)];
    for (let k = 0; k < 3; k++) if ((a[k] ?? 0) !== (b[k] ?? 0)) return (a[k] ?? 0) > (b[k] ?? 0);
    return false;
  }

  function draw() {
    const upToDate = latest && !newer();
    card.innerHTML = `
      <h2>${icon('package')}${esc(t('trinity.coreTitle'))}</h2>
      <div class="stack">
        <p>${esc(line())}</p>
        ${status?.bundled ? `<p class="dim">${esc(t('trinity.bundled', { version: status.bundled }))}</p>` : ''}
        ${latest ? `<p class="dim">${esc(upToDate ? t('trinity.latestSame', { version: latest.version }) : t('trinity.latestNewer', { version: latest.version }))}</p>` : ''}
        ${busy ? `<p class="dim">${esc(busy)}</p>` : ''}
        ${status?.duplicates?.length ? `<div class="banner warn">${esc(t('trinity.duplicates', { folders: status.duplicates.join(', ') }))}</div>` : ''}
        ${error ? `<div class="banner warn">${esc(error)}</div>` : ''}
      </div>
      <div class="row wrap">
        <button class="btn" id="trinity-check" ${busy ? 'disabled' : ''}>${icon('refresh-cw')}${esc(t('trinity.check'))}</button>
        ${latest && newer() ? `<button class="btn primary" id="trinity-update" ${busy ? 'disabled' : ''}>${icon('download')}${esc(t('trinity.updateTo', { version: latest.version }))}</button>` : ''}
      </div>`;
    refreshIcons();
    card.querySelector('#trinity-check')?.addEventListener('click', check);
    card.querySelector('#trinity-update')?.addEventListener('click', update);
  }

  async function load() {
    try {
      status = await api('trinity_status');
      if (status.message) toast(status.message);
    } catch (e) {
      error = errText(e);
    }
    draw();
  }

  async function check() {
    busy = t('trinity.checking'); error = ''; draw();
    try {
      latest = await api('trinity_check');
    } catch (e) {
      error = errText(e);
    }
    busy = ''; draw();
  }

  async function update() {
    busy = t('trinity.updating', { version: latest.version }); error = ''; draw();
    try {
      toast(await api('trinity_update'));
      status = await api('trinity_status');
    } catch (e) {
      error = errText(e);
    }
    busy = ''; draw();
  }

  draw();
  await load();
}
