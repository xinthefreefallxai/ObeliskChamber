/**
 * The launcher's Trinity page (ours; see ../trinity/README.md). It draws the shared surface from ../trinity/trinity-ui.js and adds
 * a card above it for the bundled Trinity Core code mod: the installed version, the bundled one, and a check for and install of
 * the latest release (src-tauri/src/trinity.rs).
 */
import { renderTrinity } from '../trinity/trinity-ui.js';
import { api, esc, icon, refreshIcons, toast, errText } from '../util.js';
import { t } from '../i18n.js';

export async function render(view, ctx) {
  const page = renderTrinity(view);
  ctx?.help?.(t('nav.trinityHelp'));
  const card = document.createElement('div');
  card.className = 'card trinity-core-card';
  page?.querySelector('.trinity-hero')?.after(card);
  let status = null, latest = null, busy = '', error = '';

  function line() {
    if (!status) return t('trinity.reading');
    if (!status.ready) return t('trinity.notReady');
    const i = status.installed;
    if (!i) return t('trinity.notInstalled');
    const v = i.version || t('trinity.unknownVersion');
    if (!i.has_dll) return t('trinity.damaged', { version: v, folder: i.folder });
    return t(i.enabled ? 'trinity.installed' : 'trinity.installedOff', { version: v, folder: `${status.mods_dir || 'mods'}/${i.folder}` });   // the update's own mods folder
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
    const broken = status?.installed && !status.installed.has_dll;
    const upToDate = latest && status?.ready && status.installed?.version && !newer() && !broken;
    card.innerHTML = `
      <h2>${icon('package')}${esc(t('trinity.coreTitle'))}</h2>
      <div class="stack">
        <p>${esc(line())}</p>
        ${status?.bundled ? `<p class="dim">${esc(t('trinity.bundled', { version: status.bundled }))}</p>` : ''}
        ${latest ? `<p class="dim">${esc(t(upToDate ? 'trinity.latestSame' : newer() ? 'trinity.latestNewer' : 'trinity.unverified', { version: latest.version }))}</p>` : ''}
        ${busy ? `<p class="dim">${esc(busy)}</p>` : ''}
        ${status?.duplicates?.length ? `<div class="banner warn">${esc(t('trinity.duplicates', { folders: status.duplicates.join(', ') }))}</div>` : ''}
        ${error ? `<div class="banner warn">${esc(error)}</div>` : ''}
      </div>
      <div class="row wrap">
        <button class="btn" id="trinity-check" ${busy || !status?.ready ? 'disabled' : ''}>${icon('refresh-cw')}${esc(t('trinity.check'))}</button>
        ${broken && status.installed.version ? `<button class="btn primary" id="trinity-repair" ${busy ? 'disabled' : ''}>${esc(t('trinity.repair', { version: status.installed.version }))}</button>` : ''}
        ${latest && newer() ? `<button class="btn primary" id="trinity-update" ${busy ? 'disabled' : ''}>${icon('download')}${esc(t('trinity.updateTo', { version: latest.version }))}</button>` : ''}
      </div>`;
    refreshIcons();
    card.querySelector('#trinity-check')?.addEventListener('click', check);
    card.querySelector('#trinity-update')?.addEventListener('click', () => update(false));
    card.querySelector('#trinity-repair')?.addEventListener('click', () => update(true));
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
    latest = null; busy = t('trinity.checking'); error = ''; draw();
    try {
      latest = await api('trinity_check');
    } catch (e) {
      error = errText(e);
    }
    busy = ''; draw();
  }

  async function update(repair) {
    busy = t('trinity.updating', { version: repair ? status.installed.version : latest.version }); error = ''; draw();
    try {
      toast(await api('trinity_update', { destination: status.destination, repair: repair ? [status.installed.folder, status.installed.version] : null }));
      status = await api('trinity_status');
    } catch (e) {
      error = errText(e);
    }
    busy = ''; draw();
  }

  draw();
  await load();
}
