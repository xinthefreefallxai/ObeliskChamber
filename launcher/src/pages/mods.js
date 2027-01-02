import { api, esc, icon, refreshIcons, toast, errText } from '../util.js';
import { stepDetail } from '../rusttext.js';
import { t } from '../i18n.js';

/*
 * Mods: the installed mods as the game finds them (mods.rs), in the order the game uses them, with their parts, their RomFS clashes,
 * and what a player can change: a part on or off (the mod's mod.ini, as the game's Mods menu writes it), which mod wins (the folders
 * are renamed NN-name, the order emulators use too), delete, open the folder.
 * Layout and features after metrist38/fefw-recomp #272 (launcher mod manager, GPL-3), in this launcher's look and with the game's rules.
 * The Browse tab (off unless Settings > Launcher > Browse mods is on) after metrist38/fefw-recomp #275, #289 and #291 (mod browser,
 * GPL-3): GameBanana, plus a mod list of the player's choosing; a download goes through the same install panel as an archive.
 */

const SORTS = ['likes', 'downloads', 'updated', 'newest'];
const day = (s) => (s ? new Date(s * 1000).toLocaleDateString() : '');
const count = (n) => (n >= 1e6 ? `${(n / 1e6).toFixed(1)}M` : n >= 1e3 ? `${(n / 1e3).toFixed(1)}k` : String(n));

const size = (b) =>
  b >= 1024 ** 3 ? `${(b / 1024 ** 3).toFixed(1)} GB` : b >= 1024 ** 2 ? `${(b / 1024 ** 2).toFixed(1)} MB` : `${Math.max(1, Math.round(b / 1024))} KB`;

export function resultText(row) {
  const part = t(row.part === 'sites' ? 'mods.partSites' : 'mods.codePatches');
  const details = [t(`mods.result.${row.status}`, { part }), row.reason, ...row.notes];
  const active = [row.files_on && t('mods.partRomfs'), row.dll_on && 'DLL'].filter(Boolean);
  if (active.length) details.push(t('mods.stillOn', { list: active.join(', ') }));
  return details.filter(Boolean).join(' ');
}

// Why Windows would not load a DLL (its error code, from the runtime's ObeliskChamber_mods.json). Linux has no code: its text is in the log.
export function loadReason(code) {
  if (!code) return t('mods.errLog');
  if (code === 126) return t('mods.err126');
  if (code === 127) return t('mods.err127');
  if (code === 193) return t('mods.err193');
  return t('mods.errOther', { code });
}

export function installFailure(failure) {
  const cut = failure.indexOf(': ');
  return cut < 0 ? errText(failure) : failure.slice(0, cut + 2) + errText(failure.slice(cut + 2));
}

export function groupButtons(snap, busy) {
  const on = snap.mods.some(m => !m.off_by_name && (m.state_error || (m.has_romfs && m.romfs_on) || (m.has_exefs && m.exefs_on)));
  const button = restore => `<button class="btn" data-restore="${restore}" ${busy ? 'disabled' : ''}>${esc(t(restore ? 'mods.allOn' : 'mods.allOff'))}</button>`;
  return (on ? button(false) : '') + (snap.paused ? button(true) : '');
}

export function omitted(setup) {
  return [...new Set((setup?.mod_results || []).filter(r => r.status !== 'applied').map(r => r.mod))];
}

export async function render(el, ctx) {
  let snap = null;
  let status = await api('game_status').catch(() => ({ state: 'idle' }));
  let busy = false;
  let error = '';
  let preview = null; // an inspected source waiting for Install (mod_install.rs)
  let setup = await api('setup_status').catch(() => null);
  let building = setup && setup.progress && setup.progress.state === 'running' ? setup.progress : null;
  const cfg = await api('get_config').catch(() => ({}));
  let browseOn = !!cfg.mods_browse;
  const registry = !!(cfg.mods_registry || '').trim();
  let tab = 0; // 0 installed, 1 browse
  let previewFrom = ''; // the mod a downloaded preview came from (its source is a temporary folder)
  // the Browse tab: one list of results, and the details of one mod over it
  const br = { source: registry ? 'all' : 'gamebanana', sort: 'likes', query: '', draft: '', items: [], page: 0, more: false, loading: false, loaded: false, regErr: '', gbErr: '' };
  let detail = null; // { item, data, loading, error, replace? }
  let op = null; // a long step under way ('inspect', 'install', 'download'): shown with a progress bar (mods_progress)
  let opTimer = null;
  let lastView = '', closed = false, buildError = '';
  let shownPreview = null;
  const scrollPositions = new Map();
  const enabled = m => !m.off_by_name && ((m.has_romfs && m.romfs_on) || (m.has_exefs && m.exefs_on));
  let dl = null; // active download, including a cancellation waiting for the worker

  async function load() {
    try {
      snap = await api('mods_list');
      if (preview && preview.target !== snap.target) {
        api('mods_cancel_install', { session: preview.session }).catch(() => {});
        preview = null;
        toast(t('mods.changedFolder'), 'error');
      }
      setup = await api('setup_status').catch(() => null);
      error = '';
    } catch (e) {
      error = errText(e);
    }
  }

  const running = () => status.state === 'running' || status.state === 'building';
  const locked = () => running() || busy || !!building;
  const pendingBuild = () => setup?.steps?.find(x => (x.id === 'build' || x.id === 'lift') && x.state === 'todo');
  const short = (folder) => {
    const m = snap.mods.find((x) => x.folder === folder);
    return m ? m.name : folder;
  };

  function partsChips(m) {
    const chips = [];
    if (m.off_by_name) chips.push(`<span class="chip warn">${esc(t('mods.offByName'))}</span>`);
    if (m.has_romfs) chips.push(`<span class="chip ${m.romfs_on && !m.off_by_name ? 'ok' : ''}">${icon('layers')}${esc(t('mods.partRomfs'))}</span>`);
    if (m.patches) chips.push(`<span class="chip">${icon('file-code')}${esc(t(m.patches === 1 ? 'mods.partPatch' : 'mods.partPatches', { count: m.patches }))}</span>`);
    if (m.dlls) chips.push(`<span class="chip">${icon('plug')}${esc(t('mods.partDll'))}</span>`);
    if (m.sites) chips.push(`<span class="chip">${esc(t('mods.partSites'))}</span>`);
    if (canUpdate(m) && knownNewer(m)) chips.push(`<span class="chip warn">${icon('refresh-cw')}${esc(t('mods.updateAvailable'))}</span>`);
    return chips.join('');
  }

  const modLine = (warn, ic, text) => `<p class="mod-run ${warn ? 'warn' : 'dim'}">${icon(ic)}<span>${esc(text)}</span></p>`;

  // Why Setup left the mod's code out: its patches by the last Setup's record (which may be about an older copy of the mod while a
  // build is needed, so it is worded that way then), its hooks as the next one will judge them. The rest of the mod is used.
  function leftOutLines(m) {
    if (m.off_by_name || !m.exefs_on) return '';
    const out = [];
    if (m.misplaced) out.push(modLine(true, 'circle-alert', t('mods.misplaced')));
    const rows = (setup?.mod_results || []).filter(r => r.mod === m.folder);
    for (const row of rows) {
      const applied = row.status === 'applied';
      out.push(modLine(!applied || row.notes.length > 0, applied ? 'info' : 'circle-alert', resultText(row)));
    }
    if ((m.patches && !rows.some(r => r.part === 'patches')) || (m.sites && !rows.some(r => r.part === 'sites')))
      out.push(modLine(true, 'info', t('mods.unverified')));
    return out.join('');
  }

  // What this mod's code did the last time the game ran: one line per DLL, plus hook sites this build lacks. Results for a DLL changed
  // since are left out (they may no longer hold), as are those of a mod that is off now.
  function runLines(m) {
    const run = snap.last_run;
    if (!run || m.off_by_name || !m.exefs_on) return '';
    const line = modLine;
    const out = [];
    for (const d of run.dlls.filter((x) => x.mod === m.folder && !x.changed)) {
      const p = (key, vars = {}) => t(key, { dll: d.dll, ...vars });
      if (run.active?.mod === m.folder && run.active.dll === d.dll) {
        out.push(line(true, 'circle-alert', p('mods.runInterrupted')));
        continue;
      }
      if (run.active && d.state === 'loaded') out.push(line(false, 'info', p('mods.runLoaded')));
      else if (d.state === 'loading') out.push(line(false, 'info', p('mods.runLoading')));
      else if (d.state === 'started') out.push(line(false, 'circle-check', p(d.hooks === 1 ? 'mods.runStartedOne' : 'mods.runStarted', { count: d.hooks })));
      else if (d.state === 'loaded') out.push(line(true, 'circle-alert', p(run.phase === 'started' ? 'mods.runNotStarted' : 'mods.runNotReached')));
      else if (d.state === 'load_error') out.push(line(true, 'circle-x', p('mods.runLoadError', { reason: loadReason(d.error) })));
      else if (d.state === 'not_code_mod') out.push(line(false, 'info', p('mods.runNotCodeMod')));
      else if (d.state === 'declined_early' || d.state === 'declined_init') out.push(line(true, 'circle-alert', p('mods.runDeclined', { code: d.code })));
      if (d.edits_remain) out.push(line(true, 'circle-alert', p('mods.editsRemain')));
      if (d.bad_hooks && !run.rebuilt) out.push(line(true, 'hammer', p('mods.runBadHooks', { count: d.bad_hooks })));
    }
    const miss = run.missing_sites.find((x) => x.mod === m.folder);
    if (miss && !run.rebuilt && !pendingBuild()) out.push(line(true, 'hammer', t('mods.runMissingSites', { count: miss.count })));
    return out.join('');
  }

  // A changed page can mean an edited description. Check its actual files before offering an update.
  const canUpdate = (m) => browseOn && m.top_level && !!m.gamebanana_id;
  const knownNewer = (m) => !!m.gamebanana_id && br.items.some((i) => gbId(i) === m.gamebanana_id && newer(i, m));

  // A single mod replaces the installed folder even if the page or the archive was renamed.
  function updatePreview(pv, replace) {
    if (!replace) return pv;
    const outer = pv.candidates.filter((c) => c.inside == null);
    if (outer.length === 1) {
      outer[0].name = replace;
      outer[0].exists = true;
    }
    return pv;
  }

  async function updateMod(m) {
    // A missing file ID gives us no evidence about which variant replaced it.
    tab = 1;
    ctx.help(t('mods.helpBrowse'));
    await openDetail({ source: 'gamebanana', id: m.gamebanana_id, name: m.name, page_url: m.page_url }, m.folder);
  }

  function modCard(m, rank, tops) {
    const top = m.top_level;
    const used = enabled(m);
    const pos = tops.indexOf(m.folder);
    const meta = [m.folder, m.author, m.version ? `v${m.version}` : '', size(m.bytes), m.romfs_files ? t('mods.files', { count: m.romfs_files }) : '']
      .filter(Boolean)
      .map(esc)
      .join(' · ');
    const dis = locked() ? 'disabled' : '';
    // off because a parent folder's name starts with - or _: only renaming that folder helps
    const partsDis = dis || (m.state_error || m.off_by_parent ? 'disabled' : '');
    return `
      <div class="card mod-card installed-mod ${used ? '' : 'mod-off'}" data-mod="${esc(m.folder)}">
        <div class="mod-head">
          ${m.thumb ? `<img class="mod-thumb" src="${esc(m.thumb)}" alt="">` : ''}
          <div class="mod-title">
            <h3>${used ? `<span class="mod-rank">${rank}</span>` : ''}${esc(m.name)}</h3>
            ${knownNewer(m) ? `<span class="warn">${esc(t('mods.updateAvailable'))}</span>` : ''}
            ${m.off_by_parent ? `<p class="warn">${esc(t('mods.offByParentHint'))}</p>` : ''}
            ${m.state_error ? `<p class="danger">${esc(errText(m.state_error))}</p>` : ''}
            ${leftOutLines(m)}
            ${runLines(m)}
          </div>
        </div>
        <div class="row wrap">
          ${m.has_romfs ? `<button class="btn" data-act="romfs" aria-pressed="${!!(m.romfs_on && !m.off_by_name)}" data-help="${esc(t(m.off_by_parent ? 'mods.offByParentHint' : 'mods.romfsHint'))}" ${partsDis}>${icon(m.romfs_on && !m.off_by_name ? 'circle-check' : 'circle')}${esc(t('mods.partRomfs'))} · ${esc(t(m.romfs_on && !m.off_by_name ? 'common.on' : 'common.off'))}</button>` : ''}
          ${m.has_exefs ? `<button class="btn" data-act="exefs" aria-pressed="${!!(m.exefs_on && !m.off_by_name)}" data-help="${esc(t(m.off_by_parent ? 'mods.offByParentHint' : 'mods.exefsHint'))}" ${partsDis}>${icon(m.exefs_on && !m.off_by_name ? 'circle-check' : 'circle')}${esc(t('mods.partExefs'))} · ${esc(t(m.exefs_on && !m.off_by_name ? 'common.on' : 'common.off'))}</button>` : ''}
          ${top ? `<button class="btn quiet" data-act="up" data-help="${esc(t('mods.upHint'))}" ${dis || pos <= 0 ? 'disabled' : ''}>${icon('arrow-up')}${esc(t('mods.up'))}</button>
          <button class="btn quiet" data-act="down" data-help="${esc(t('mods.downHint'))}" ${dis || pos < 0 || pos >= tops.length - 1 ? 'disabled' : ''}>${icon('arrow-down')}${esc(t('mods.down'))}</button>` : ''}
        </div>
        <details class="mod-tools"><summary data-act="details">${esc(t('settings.details'))}</summary>
          <div class="chips">${partsChips(m)}</div>
          <div class="dim mod-meta">${meta}</div>
          ${m.description ? `<p class="dim mod-desc">${esc(m.description)}</p>` : ''}
          <div class="row wrap">
          ${canUpdate(m) ? `<button class="btn quiet" data-act="update" data-help="${esc(t('mods.updateHint'))}" ${dis || preview ? 'disabled' : ''}>${icon('refresh-cw')}${esc(t('mods.checkUpdate'))}</button>` : ''}
          <button class="btn quiet" data-act="open">${icon('folder-open')}${esc(t('mods.open'))}</button>
          <button class="btn quiet" data-act="delete" ${dis}>${icon('trash-2')}${esc(t('mods.delete'))}</button>
          </div>
        </details>
      </div>`;
  }

  // Code patches and hooks are compiled into ObeliskChamber.exe by Setup: the banner says so and runs that build here.
  function buildBanner() {
    if (building) {
      const pct = building.total ? Math.floor((100 * building.done) / building.total) : null;
      return `<div class="card"><h2>${icon('hammer')}${esc(t('mods.building'))}</h2><p class="dim">${esc(building.message || '')}</p>
        <progress max="100" ${pct === null ? '' : `value="${pct}"`}></progress></div>`;
    }
    const step = pendingBuild();
    if (!step) return '';
    return `<div class="banner warn">${icon('hammer')}<div><strong>${esc(t('mods.buildNeeded'))}</strong> ${esc(stepDetail(step))}</div>
      <span class="row"><button class="btn primary" id="mods-build" ${running() || busy ? 'disabled' : ''}>${icon('hammer')}${esc(t('mods.buildNow'))}</button>
      <button class="btn quiet" id="mods-to-setup" ${busy ? 'disabled' : ''}>${esc(t('mods.openSetup'))}</button></span></div>`;
  }

  function destination() {
    if (snap.version === '') return `<p class="path">${esc(t('mods.chooseGame'))} ${esc(snap.mods_dir)}</p>`;
    const text = t('mods.showing', { version: snap.version, dir: snap.mods_dir });
    const other = snap.prepared === snap.version ? '' : t('mods.prepared', { version: snap.prepared || '—' });
    return `<p class="path">${esc(text)} ${esc(other)}</p>`;
  }

  function installCard() {
    if (!preview) return '';
    const include = (c) => !c.done && (c.include ?? (c.inside == null));
    const rows = preview.candidates
      .map(
        (c, i) => `<div class="field install-pick${include(c) ? '' : ' mod-off'}" data-i="${i}">
          <label class="pick-check"><input type="checkbox" data-pick="${i}" aria-label="${esc(t('mods.installThis'))} · ${esc(c.typed ?? c.name)}" ${c.exists ? `aria-describedby="replacement-${i}"` : ''} ${c.done || busy ? 'disabled' : ''} ${include(c) ? 'checked' : ''}>${esc(t('mods.installThis'))}</label>
          <div class="install-name">
            <input type="text" data-name="${i}" value="${esc(c.typed ?? c.name)}" ${c.done || busy ? 'disabled' : ''} maxlength="100" aria-label="${esc(t('mods.installName'))} · ${esc(c.name)}" ${c.exists ? `aria-describedby="replacement-${i}"` : ''}>
            <div class="chips">
              ${c.has_romfs ? `<span class="chip">${icon('layers')}${esc(t('mods.partRomfs'))}</span>` : ''}
              ${c.patches ? `<span class="chip">${icon('file-code')}${esc(t(c.patches === 1 ? 'mods.partPatch' : 'mods.partPatches', { count: c.patches }))}</span>` : ''}
              ${c.dlls ? `<span class="chip">${icon('plug')}${esc(t('mods.partDll'))}</span>` : ''}
              <span class="chip">${esc(size(c.bytes))}</span>
              <span class="chip warn" id="replacement-${i}" data-replaces="${i}" ${c.exists ? '' : 'hidden'}>${esc(t('mods.installReplaces'))}</span>
              ${c.inside != null ? `<span class="chip">${esc(t('mods.installInside', { mod: preview.candidates[c.inside]?.name || '' }))}</span>` : ''}
            </div>
            ${c.rel ? `<div class="faint mod-meta">${esc(c.rel)}</div>` : ''}
          </div>
        </div>`,
      )
      .join('');
    // mods inside another one (variants) are listed, but not counted as mods found
    const outer = preview.candidates.filter((c) => c.inside == null);
    return `
      <div class="card install-card" tabindex="0">
        <h2>${icon('download')}${esc(t('mods.installTitle'))}</h2>
        ${destination()}
        <div class="path">${esc(previewFrom || preview.source)}</div>
        <p class="dim">${esc(t(outer.length === 1 ? 'mods.installFoundOne' : 'mods.installFoundMany', { count: outer.length }))}</p>
        ${preview.failure ? `<div class="banner warn">${esc(preview.failure)}</div>` : ''}
        <div class="fields">${rows}</div>
        <div class="field" data-help="${esc(t('mods.installWinHint'))}"><label class="name" for="install-win">${esc(t('mods.installWin'))}</label><div class="control"><label class="switch"><input type="checkbox" id="install-win" ${busy ? 'disabled' : ''} ${preview.win ? 'checked' : ''}>${esc(t(preview.win ? 'common.on' : 'common.off'))}</label></div></div>
        <div class="row"><button class="btn primary" id="install-go" ${busy ? 'disabled' : ''}>${icon('download')}${esc(t('mods.install'))}</button>
          <button class="btn quiet" id="install-cancel" ${busy ? 'disabled' : ''}>${esc(t('common.cancel'))}</button></div>
      </div>`;
  }

  async function addFrom(kind) {
    const target = snap.target;
    const path = await api(kind === 'archive' ? 'mods_pick_archive' : 'mods_pick_folder').catch((e) => (toast(errText(e), 'error'), null));
    if (!path || closed) return;
    busy = true;
    startOp(kind === 'archive' ? 'inspect' : 'folder');
    draw();
    try {
      preview = await api('mods_inspect', { target, path });
      preview.target = target;
      previewFrom = '';
    } catch (e) {
      toast(errText(e), 'error');
    }
    busy = false;
    endOp();
    draw();
  }

  const typedName = (c, i) => (el.querySelector(`[data-name="${i}"]`)?.value || c.name).trim();

  // As a folder name is typed: whether an installed mod has it (its "Replaces" chip)
  let nameTimer = null;
  function nameTyped(i) {
    clearTimeout(nameTimer);
    nameTimer = setTimeout(async () => {
      const pv = preview;
      const c = pv?.candidates[i];
      if (!c) return;
      const name = typedName(c, i);
      const taken = await api('mods_install_replaces', { target: pv.target, session: pv.session, picks: [{ rel: c.rel, name }] }).catch(() => null);
      const chip = el.querySelector(`[data-replaces="${i}"]`);
      if (taken && chip && preview === pv && typedName(c, i) === name) {
        chip.hidden = !taken[0];
        c.exists = !!taken[0];
        for (const input of el.querySelectorAll(`[data-name="${i}"], [data-pick="${i}"]`)) {
          if (c.exists) input.setAttribute('aria-describedby', chip.id);
          else input.removeAttribute('aria-describedby');
        }
      }
    }, 250);
  }

  async function installNow() {
    const pv = preview;
    const chosen = pv.candidates.map((c, i) => ({ c, i })).filter(({ c, i }) => !c.done && el.querySelector(`[data-pick="${i}"]`)?.checked);
    const picks = chosen.map(({ c, i }) => ({ rel: c.rel, name: typedName(c, i), replace: false }));
    if (!picks.length) return toast(t('mods.installNone'), 'error');
    const win = !!el.querySelector('#install-win')?.checked;
    const session = pv.session;
    const taken = await api('mods_install_replaces', { target: pv.target, session: pv.session, picks }).catch((e) => { toast(errText(e), 'error'); return null; });
    if (!taken) return;
    if (preview !== pv || busy) return;
    if (taken) {
      const asked = taken.filter(Boolean);
      if (asked.length && !(await ctx.confirm(t('mods.installReplaceAsk', { list: asked.join(', ') }), t('mods.installReplaceYes'), t('common.no')))) return;
      if (preview !== pv || busy) return;
      picks.forEach((p, k) => (p.replace = !!taken[k]));
    }
    busy = true;
    startOp('install');
    draw();
    try {
      const r = await api('mods_install', { target: pv.target, session, picks, win, approved: taken });
      toast(t(r.replaced && !r.note ? 'mods.installedReplaced' : 'mods.installed', { list: r.names.join(', ') }), 'ok');
      if (r.note) toast(r.note, 'error');
      if (r.failed) {
        for (const c of pv.candidates) if (r.finished.includes(c.rel)) c.done = true;
        pv.failure = t('mods.partial', { list: r.names.join(', '), why: installFailure(r.failed) }) + (r.note ? ' ' + r.note : '');
      } else {
        preview = null;
        previewFrom = '';
      }
    } catch (e) {
      toast(errText(e), 'error');
    }
    busy = false;
    endOp();
    await load();
    draw();
  }

  // the rank is the place among the mods the game uses (an off mod has none)
  function modCards(tops) {
    let rank = 0;
    return snap.mods
      .map((m) => {
        const used = enabled(m);
        return modCard(m, used ? ++rank : 0, tops);
      })
      .join('');
  }

  function clashesCard() {
    if (!snap.clashes.length) return '';
    return `
      <details id="mod-clashes">
        <summary id="show-clashes" class="warn">${esc(t('mods.clashes'))} · ${snap.clashes.length}</summary>
        <p class="dim">${esc(t(snap.priority === 'first' ? 'mods.clashesFirst' : 'mods.clashesLast'))}</p>
        ${snap.clashes
          .map(
            (c) => `<details class="clash"><summary>${esc(t(c.files === 1 ? 'mods.clashOne' : 'mods.clashMany', { winner: short(c.winner), loser: short(c.loser), count: c.files }))}</summary>
              <ul class="notes">${c.examples.map((p) => `<li><code>${esc(p)}</code></li>`).join('')}${c.files > c.examples.length ? `<li class="faint">${esc(t('mods.andMore', { count: c.files - c.examples.length }))}</li>` : ''}</ul></details>`,
          )
          .join('')}
      </details>`;
  }

  function draw() {
    if (closed) return;
    if (!snap) {
      el.innerHTML = `<div class="page">${error ? `<div class="banner danger">${icon('circle-x')}<div>${esc(error)}</div></div>` : `<p class="dim">${icon('loader-circle', 'spin')}${esc(t('mods.reading'))}</p>`}</div>`;
      refreshIcons();
      return;
    }
    const tops = snap.mods.filter((m) => m.top_level).map((m) => m.folder);
    const view = tab === 0 ? 'installed' : detail ? `detail:${detail.item.id}` : 'results';
    const scroller = el.querySelector('.page-scroll');
    const search = el.querySelector('#browse-q:focus');
    const selection = search && [search.selectionStart, search.selectionEnd, search.selectionDirection];
    if (scroller) scrollPositions.set(lastView, scroller.scrollTop);
    const keep = scrollPositions.get(view) || 0;
    const opened = [...el.querySelectorAll('details[open]')].map(d => d.id || d.closest('[data-mod]')?.dataset.mod);
    const enteringReview = tab === 0 && preview && preview !== shownPreview;
    if (tab === 0) shownPreview = preview;
    lastView = view;
    el.innerHTML = `
      <div class="page mods-page">
        ${tabsBar()}
        <div class="page-scroll">
          ${error ? `<div class="banner danger">${icon('circle-x')}<div>${esc(error)}</div></div>` : ''}
          ${running() ? `<div class="banner warn">${icon('triangle-alert')}<div>${esc(t('mods.gameRunning'))}</div></div>` : ''}
          ${workCard()}
          ${tab === 1 ? browseView() : installedView(tops)}
        </div>
      </div>`;
    refreshIcons();
    const sc = el.querySelector('.page-scroll');
    for (const d of el.querySelectorAll('details')) {
      const id = d.id || d.closest('[data-mod]')?.dataset.mod;
      if (id && opened.includes(id)) d.open = true;
    }
    if (sc && keep) sc.scrollTop = keep;
    if (selection) {
      const q = el.querySelector('#browse-q');
      q?.focus({ preventScroll: true });
      q?.setSelectionRange(...selection);
    }
    if (tab === 1 && detail && !keep && !dl) el.querySelector('#browse-back')?.focus();
    if (enteringReview) {
      const review = el.querySelector('.install-card');
      review?.focus({ preventScroll: true });
      review?.scrollIntoView({ block: 'start' });
    }
    wire(tops);
    if (tab === 1) wireBrowse();
    el.querySelector('#cancel-download')?.addEventListener('click', cancelDownload);
    if (op) el.querySelector('.work-card')?.scrollIntoView({ block: 'nearest' });
    if (op && !opTimer) opTimer = setInterval(pollProgress, 300);
    if (!op && opTimer) {
      clearInterval(opTimer);
      opTimer = null;
    }
  }

  // ---- a long step's progress ----

  const OP_TEXT = { inspect: 'mods.opInspect', folder: 'mods.opInspectFolder', install: 'mods.opInstall', download: 'mods.opDownload' };
  let lastProgress = null;

  function progressText(p) {
    if (!p) return t(OP_TEXT[op] || 'mods.opInstall');
    const v = { done: p.done ? size(p.done) : '0 KB', total: size(p.total) };
    if (p.stage === 'download') return t(p.total ? 'mods.stageDownload' : 'mods.stageDownloadSome', v);
    if (p.stage === 'unpack') return t(p.total ? 'mods.stageUnpack' : 'mods.stageUnpackSome', v);
    return t('mods.stageInstall', v);
  }

  function workCard() {
    if (!op) return '';
    const p = lastProgress;
    const pct = p && p.total ? Math.min(100, Math.floor((100 * p.done) / p.total)) : null;
    return `<div class="card work-card"><h2>${icon('loader-circle', 'spin')}<span id="op-text">${esc(progressText(p))}</span></h2>
      <progress id="op-progress" aria-labelledby="op-text" max="100" ${pct === null ? '' : `value="${pct}"`}></progress>
      ${dl ? `<button id="cancel-download" class="btn" ${dl.cancelling ? 'disabled' : ''}>${esc(t(dl.cancelling ? 'mods.cancelling' : 'mods.cancelDownload'))}</button>` : ''}</div>`;
  }

  async function pollProgress() {
    if (!op) return;
    const p = await api('mods_progress').catch(() => null);
    if (!op) return;
    lastProgress = p;
    const text = el.querySelector('#op-text');
    if (text) text.textContent = progressText(p);
    const bar = el.querySelector('#op-progress');
    if (bar) {
      if (p && p.total) bar.value = Math.min(100, Math.floor((100 * p.done) / p.total));
      else bar.removeAttribute('value'); // a moving bar: the size isn't known
    }
  }

  function startOp(name) {
    op = name;
    lastProgress = null;
  }

  function endOp() {
    op = null;
    lastProgress = null;
  }

  function tabsBar() {
    const names = [t('mods.tabInstalled'), t('mods.tabBrowse')];
    return `<div class="tabs">
      <button class="turn" tabindex="-1" data-turn="-1" aria-hidden="true">« <span class="key kbd">Q</span><span class="key pad">L</span></button>
      <div class="tablist" role="tablist">${names
        .map((n, i) => `<button class="tab ${i === tab ? 'active' : ''}" role="tab" data-tab="${i}" aria-selected="${i === tab}">${esc(n)}</button>`)
        .join('')}</div>
      <button class="turn" tabindex="-1" data-turn="1" aria-hidden="true"><span class="key kbd">E</span><span class="key pad">R</span> »</button>
    </div>`;
  }

  // the intro follows the game's settings: [fs] mod_priority for files, [mods] exefs_order for code patches (only when a mod has some)
  function introText(patches) {
    const first = snap.priority === 'first';
    let s = t(first ? 'mods.introFirst' : 'mods.introLast');
    const caseSensitive = snap.exefs_order === 'case_sensitive';
    if (patches) {
      s += ` ${t(first ? 'mods.patchOrderFirst' : 'mods.patchOrderLast', { how: t(caseSensitive ? 'mods.patchOrderCaseSensitive' : 'mods.patchOrderIgnoreCase') })}`;
      // the list sorts by name bytes with `first` and ignoring case with `last`: with the other patch order, names that differ
      // only in upper and lower case can be patched in another order than the list shows
      if (first !== caseSensitive) s += ` ${t('mods.patchOrderCase')}`;
    }
    return s;
  }

  function installedView(tops) {
    const patches = snap.mods.some((m) => m.patches || m.sites);
    return `
        ${snap.recovered ? `<div class="banner ok">${icon('circle-check')}<div>${esc(t('mods.recovered', { count: snap.recovered }))}</div></div>` : ''}
        ${installCard()}
        ${buildError ? `<div class="banner danger" role="alert">${esc(buildError)}</div>` : ''}
        ${buildBanner()}
        <div class="card mod-actions">
          <div class="row wrap"><h2>${esc(t('mods.enabledCount', { count: snap.mods.filter(enabled).length, total: snap.mods.length }))}</h2>
            <button class="btn primary" id="mods-add-archive" data-help="${esc(t('mods.addArchiveHint'))}" ${locked() || preview ? 'disabled' : ''}>${icon('file-archive')}${esc(t('mods.addArchive'))}</button>
            <button class="btn" id="mods-add-folder" data-help="${esc(t('mods.addFolderHint'))}" ${locked() || preview ? 'disabled' : ''}>${icon('folder-search')}${esc(t('mods.addFolder'))}</button>
          </div>
          <details id="mod-options"><summary id="show-mod-options">${esc(t('mods.tools'))}</summary>
          ${destination()}
          <div class="row wrap">
            <button class="btn" id="mods-folder">${icon('folder-open')}${esc(t('mods.openFolder'))}</button>
            ${groupButtons(snap, locked() || preview)}
            <button class="btn quiet" id="mods-refresh">${icon('refresh-cw')}${esc(t('mods.refresh'))}</button></div>
          <p class="dim">${esc(introText(patches))}</p>
          ${patches ? `<div class="banner info">${icon('hammer')}<div>${esc(t('mods.patchesNote'))}</div></div>` : ''}
          </details>
          ${snap.mods.some((m) => m.dlls) && !snap.dll_mods ? `<div class="banner warn">${icon('plug')}<div>${esc(t('mods.dllOff'))}</div></div>` : ''}
        </div>
        ${clashesCard()}
        ${snap.mods.length ? modCards(tops) : `<div class="card"><p class="dim">${esc(t('mods.none', { dir: snap.mods_dir }))}</p></div>`}`;
  }

  // ---- Browse ----

  const gbId = (i) => i.gamebanana_id || (i.source === 'gamebanana' ? i.id : null);
  const keyOf = (i) => (gbId(i) ? `gb:${gbId(i)}` : `${i.source}:${i.id}`);
  // an installed mod that came from this item: same GameBanana id, or the same page
  const installedOf = (i) => snap.mods.find((m) => (gbId(i) && m.gamebanana_id === gbId(i)) || (m.page_url && m.page_url === i.page_url));
  const newer = (i, m) => m && m.source_updated && i.updated_at > m.source_updated;

  function itemChips(i) {
    const m = installedOf(i);
    const chips = [];
    if (i.source === 'registry') chips.push(`<span class="chip ok">${icon('star')}${esc(t('mods.featured'))}</span>`);
    if (m) chips.push(newer(i, m) ? `<span class="chip warn">${icon('refresh-cw')}${esc(t('mods.updateAvailable'))}</span>` : `<span class="chip ok">${icon('circle-check')}${esc(t('mods.isInstalled'))}</span>`);
    if (i.category) chips.push(`<span class="chip">${esc(i.category)}</span>`);
    if (i.likes) chips.push(`<span class="chip">${icon('heart')}${esc(count(i.likes))}</span>`);
    if (i.downloads) chips.push(`<span class="chip">${icon('download')}${esc(count(i.downloads))}</span>`);
    return chips.join('');
  }

  function browseCard(i, n) {
    const meta = [i.author, i.version ? `v${i.version}` : '', day(i.updated_at)].filter(Boolean).map(esc).join(' · ');
    return `<article class="card mod-card browse-result">
      <div class="mod-head">
        ${i.thumbnail_url ? `<img class="mod-thumb" src="${esc(i.thumbnail_url)}" alt="" loading="lazy">` : `<div class="mod-thumb none">${icon('package')}</div>`}
        <div class="mod-title">
          <h3>${esc(i.name)}</h3>
          <div class="dim mod-meta">${meta}</div>
          <div class="chips">${itemChips(i)}</div>
          ${i.summary ? `<p class="dim mod-desc">${esc(i.summary)}</p>` : ''}
        </div>
        <button class="btn" data-browse="${n}" aria-label="${esc(t('mods.details'))} · ${esc(i.name)}">${icon('info')}${esc(t('mods.details'))}</button>
      </div>
    </article>`;
  }

  function sortOptions(query, source, sort) {
    // GameBanana's search endpoint uses different orders than its index.
    const search = source !== 'registry' && !!query.trim();
    const sorts = search || source === 'registry' ? SORTS.slice(0, 3) : SORTS;
    const selected = sorts.includes(sort) ? sort : 'updated';
    return sorts.map(s => `<option value="${s}" ${s === selected ? 'selected' : ''}>${esc(t(`mods.${search ? 'searchSort' : 'sort'}.${s}`))}</option>`).join('');
  }

  function browseView() {
    if (!browseOn) return `<div class="card"><h2>${esc(t('mods.browseTitle'))}</h2>
      <p>${esc(t('mods.optIn'))}</p><div class="row"><button class="btn primary" id="enable-browse" ${busy ? 'disabled' : ''}>${esc(t('mods.enable'))}</button></div></div>`;
    if (detail) return detailView();
    const sources = ['all', 'registry', 'gamebanana'];
    const errs = [br.regErr && t('mods.registryError', { error: br.regErr }), br.gbErr && t('mods.gamebananaError', { error: br.gbErr })].filter(Boolean);
    const retryNext = br.gbErr && br.page > 0;
    return `
      <div class="card browse-tools">
        <div class="row wrap browse-bar">
          <input type="text" id="browse-q" enterkeyhint="search" maxlength="100" value="${esc(br.draft)}" placeholder="${esc(t('mods.searchPlaceholder'))}" aria-label="${esc(t('mods.search'))}" aria-describedby="browse-hint">
          <button class="btn primary" id="browse-go">${icon('search')}${esc(t('mods.search'))}</button>
          <select id="browse-sort" aria-label="${esc(t('mods.sort'))}">${sortOptions(br.draft, br.source, br.sort)}</select>
          ${registry ? `<select id="browse-source" aria-label="${esc(t('mods.source'))}">${sources.map(s => `<option value="${s}" ${s === br.source ? 'selected' : ''}>${esc(t(`mods.source.${s}`))}</option>`).join('')}</select>` : ''}
        </div>
        <div id="browse-hint" role="alert" class="warn"></div>
        <div class="browse-info">
          <details id="browse-trust"><summary>${esc(t('mods.browseSafety'))}</summary><p>${esc(t('mods.browseCompat'))}</p></details>
          <span role="status" class="dim">${registry ? '' : 'GameBanana · '}${esc(br.loading ? t('mods.browseLoading') : t('mods.browseCount', { count: br.items.length }))}</span>
        </div>
      </div>
      ${errs.length && !retryNext ? `<div class="banner danger" role="alert">${icon('wifi-off')}<div>${errs.map(e => `<p>${esc(e)}</p>`).join('')}</div><button class="btn" id="browse-retry">${esc(t('mods.browseRetry'))}</button></div>` : ''}
      ${br.items.map(browseCard).join('')}
      ${!br.loading && br.loaded && !br.items.length && !errs.length ? `<div class="card"><p class="dim">${esc(t('mods.browseNone'))}</p></div>` : ''}
      ${retryNext ? `<div class="banner danger" role="alert">${esc(t('mods.gamebananaError', { error: br.gbErr }))}</div>` : ''}
      ${br.loading && !br.items.length ? `<p class="dim">${icon('loader-circle', 'spin')}${esc(t('mods.browseLoading'))}</p>` : ''}
      ${br.items.length && (br.loading || br.more || retryNext) ? `<div class="row"><button class="btn" id="browse-more" aria-busy="${br.loading}">${br.loading ? icon('loader-circle', 'spin') : icon('chevrons-down')}${esc(t(br.loading ? 'mods.browseLoading' : retryNext ? 'mods.browseRetry' : 'mods.browseMore'))}</button></div>` : ''}`;
  }

  function fileRow(f, installed) {
    const reason = !/^.+\.(zip|7z)$/i.test(f.name) ? 'mods.manualFile' : f.size_bytes > 4 * 1024 ** 3 ? 'mods.tooLarge' : '';
    const meta = [f.size_bytes ? size(f.size_bytes) : t('mods.sizeUnknown'), day(f.added_at)].filter(Boolean);
    const failed = detail.failed === f.id;
    const label = t(failed ? 'mods.browseRetry' : 'mods.review');
    return `<div class="field browse-file" ${reason ? 'tabindex="0"' : ''}>
      <div class="install-name">
        <strong>${esc(f.name)}</strong>
        <div class="dim mod-meta">${meta.map(esc).join(' · ')} ${installed ? `<span class="chip ok">${esc(t('mods.installedFile'))}</span>` : ''}</div>
        ${f.description ? `<p class="dim mod-desc">${esc(f.description)}</p>` : ''}
        ${reason ? `<p class="warn">${esc(t(reason))}</p>` : ''}
        ${failed ? `<p role="alert" class="danger">${esc(detail.error)}</p>` : ''}
      </div>
      ${reason ? '' : `<div class="control"><button class="btn primary" data-file="${esc(f.id)}" aria-label="${esc(label)} · ${esc(f.name)}" ${locked() || preview ? 'disabled' : ''}>${icon('download')}${esc(label)}</button></div>`}
    </div>`;
  }

  function detailView() {
    const d = detail.data;
    const i = d?.item || detail.item;
    const installed = detail.replace ? snap.mods.find(m => m.folder === updateFolder(i, detail.replace)) : installedOf(i);
    const meta = [i.author, i.version ? `v${i.version}` : '', day(i.updated_at)].filter(Boolean).map(esc).join(' · ');
    const description = d?.description || i.summary;
    return `
      <div class="row wrap">
        <button class="btn quiet" id="browse-back" ${dl ? 'disabled' : ''}>${icon('arrow-left')}${esc(t(detail.replace ? 'mods.backInstalled' : 'mods.back'))}</button>
        ${i.page_url ? `<button class="btn quiet" id="browse-page">${icon('external-link')}${esc(t('mods.openPage'))}</button>` : ''}
      </div>
      <div class="card mod-card browse-result">
        <div class="mod-head">
          ${i.thumbnail_url ? `<img class="mod-thumb" src="${esc(i.thumbnail_url)}" alt="">` : ''}
          <div class="mod-title"><h3>${esc(i.name)}</h3><div class="dim mod-meta">${meta}</div><div class="chips">${itemChips(i)}</div></div>
        </div>
        ${detail.loading ? `<p role="status" class="dim">${icon('loader-circle', 'spin')}${esc(t('mods.browseLoading'))}</p>` : ''}
        ${detail.error && !d ? `<div class="banner danger" role="alert"><div>${esc(detail.error)}</div><button class="btn" id="detail-retry">${esc(t('mods.browseRetry'))}</button></div>` : ''}
      </div>
      ${d ? `<div class="card browse-files">
        <h2>${icon('file-archive')}${esc(t('mods.filesTitle'))} · ${d.files.length}</h2>
        ${preview ? `<div class="banner info">${icon('info')}<div>${esc(t('mods.installPending'))}</div></div>` : ''}
        ${detail.advice ? `<p class="warn">${esc(detail.advice)}</p>` : ''}
        <p class="dim">${esc(t(d.files.length ? 'mods.downloadNote' : 'mods.noFiles'))}</p>
        <div class="fields">${d.files.map(f => fileRow(f, installed?.source_file_id === f.id)).join('')}</div>
      </div>` : ''}
      ${description ? `<details id="mod-description"><summary>${esc(t('mods.aboutMod'))}</summary><p class="mod-long" tabindex="0">${esc(description)}</p></details>` : ''}
      ${d?.screenshots.length ? `<details id="mod-gallery"><summary>${esc(t('mods.screenshots', { count: d.screenshots.length }))}</summary>
        <div class="mod-shots">${d.screenshots.map((u, n) => `<img tabindex="0" src="${esc(u)}" alt="${esc(t('mods.shot', { name: i.name, number: n + 1 }))}" loading="lazy">`).join('')}</div></details>` : ''}`;
  }

  let ask = 0; // the newest list request: an answer to an older one (another search, sort or source) is dropped
  async function fetchPage(next) {
    const mine = ++ask;
    br.loading = true;
    let firstNew = -1;
    br.gbErr = '';
    if (!next) {
      br.regErr = '';
      br.items = [];
      br.page = 0;
      br.more = false;
    }
    draw();
    const page = next ? br.page + 1 : 1;
    try {
      const r = await api('mods_browse', { source: br.source, sort: br.sort, query: br.query, page });
      if (mine !== ask) return;
      // later GameBanana pages can repeat a mod (the list moves) or a featured one: keep the first
      const seen = new Set(next ? br.items.map(keyOf) : []);
      const fresh = r.items.filter((i) => !seen.has(keyOf(i)) && seen.add(keyOf(i)));
      // the first new card, or the last one when a Load more brought nothing new (the button may be gone then)
      firstNew = next && !r.gamebanana_error ? (fresh.length ? br.items.length : br.items.length - 1) : -1;
      br.items = next ? [...br.items, ...fresh] : fresh;
      br.more = r.has_more;
      if (!next) br.regErr = r.registry_error || '';
      br.gbErr = r.gamebanana_error || '';
      if (!r.gamebanana_error) br.page = page;
    } catch (e) {
      if (mine !== ask) return;
      br.gbErr = errText(e);
    }
    br.loading = false;
    br.loaded = true;
    if (tab !== 1 || detail) return;
    // Keep the native input alive until the IME has committed the candidate.
    const composing = el.querySelector('#browse-q[data-composing]');
    if (composing) {
      composing.addEventListener('compositionend', () => setTimeout(() => {
        if (mine === ask && tab === 1 && !detail) draw();
      }, 0), { once: true });
      return;
    }
    const focusNew = el.querySelector('#browse-more:focus');
    draw();
    if (firstNew >= 0 && focusNew) {
      const card = el.querySelector(`[data-browse="${firstNew}"]`);
      card?.focus({ preventScroll: true });
      card?.closest('.browse-result')?.scrollIntoView({ block: 'nearest' }); // only moves the list when that card is out of view
    }
  }

  async function openDetail(i, replace) {
    detail = { item: i, replace, data: null, loading: true, error: '' };
    draw();
    const shown = detail;
    try {
      shown.data = await api('mods_browse_detail', { source: i.source, id: i.id });
      if (detail !== shown || closed) return;
      if (replace) {
        const mod = snap.mods.find(m => m.folder === updateFolder(shown.data.item, replace));
        const files = shown.data.files;
        const inst = files.find(f => f.id === mod?.source_file_id);
        const known = inst && (files.length === 1 || files.every(f => f.added_at));
        if (known && !files.some(f => f.added_at > inst.added_at)) {
          toast(t('mods.upToDate', { name: i.name }), 'ok');
          if (tab === 1) backToResults();
          else detail = null;
          return;
        }
        shown.advice = t(known ? 'mods.updatePick' : 'mods.updateUnknown', { name: i.name });
      }
    } catch (e) {
      shown.error = errText(e);
    }
    shown.loading = false;
    if (detail === shown && tab === 1) draw(); // not if the player went back (or opened another mod) meanwhile
  }

  // Reordering can renumber folders while the chooser is open. Only follow an unambiguous move.
  function updateFolder(item, folder) {
    const id = gbId(item);
    if (!folder || !id) return;
    const matches = snap.mods.filter((m) => m.gamebanana_id === id);
    if (matches.some((m) => m.folder === folder)) return folder;
    const tops = matches.filter((m) => m.top_level);
    if (tops.length === 1) return tops[0].folder;
  }

  async function download(f) {
    if (locked() || preview) return;
    const target = snap.target;
    const { item } = detail.data;
    const replace = updateFolder(item, detail.replace);
    dl = { cancelling: false };
    detail.error = '';
    detail.failed = null;
    busy = true;
    startOp('download');
    draw();
    el.querySelector('#cancel-download')?.focus();
    try {
      const pv = await api('mods_download', { target, item, file: f });
      if (dl.cancelling) {
        // Cancellation can race a completed inspection. Release its staging session too.
        await api('mods_cancel_install', { session: pv.session });
      } else {
        pv.target = target;
        preview = updatePreview(pv, replace);
        previewFrom = `${item.name} · ${f.name}`;
        tab = 0;
        ctx.help(t('mods.help'));
      }
    } catch (e) {
      if (!dl.cancelling || String(e) !== 'Download cancelled.') {
        detail.failed = f.id;
        detail.error = errText(e);
      }
    }
    dl = null;
    busy = false;
    endOp();
    draw();
    if (tab === 1) {
      const retry = [...el.querySelectorAll('[data-file]')].find(b => b.dataset.file === f.id);
      retry?.focus();
      retry?.closest('.browse-file')?.scrollIntoView({ block: 'nearest' });
    }
  }

  async function cancelDownload() {
    const pending = dl;
    if (!pending || pending.cancelling) return;
    pending.cancelling = true;
    draw();
    try {
      await api('mods_cancel_download');
    } catch (e) {
      if (pending !== dl) return;
      pending.cancelling = false;
      toast(errText(e), 'error');
      draw();
    }
  }

  function backToResults() {
    const item = detail.item;
    const fromUpdate = detail.replace;
    detail = null;
    if (fromUpdate) {
      tab = 0;
      ctx.help(t('mods.help'));
    }
    draw();
    const target = fromUpdate
      ? [...el.querySelectorAll('[data-mod]')].find(card => card.dataset.mod === fromUpdate)?.querySelector('summary')
      : el.querySelector(`[data-browse="${br.items.indexOf(item)}"]`);
    target?.focus({ preventScroll: true });
    (target?.closest('.browse-result') || target)?.scrollIntoView({ block: 'nearest' });
  }

  function wireBrowse() {
    el.querySelector('#enable-browse')?.addEventListener('click', async () => {
      if (busy) return;
      busy = true;
      try {
        const config = await api('get_config');
        await api('save_config', { config: { ...config, mods_browse: true } });
        browseOn = true;
      } catch (e) {
        toast(errText(e), 'error');
      } finally {
        busy = false;
      }
      if (browseOn) {
        fetchPage(false);
        el.querySelector('#browse-q')?.focus();
      }
    });
    const q = el.querySelector('#browse-q');
    const sort = el.querySelector('#browse-sort');
    const source = el.querySelector('#browse-source');
    const search = () => {
      const query = q.value.trim();
      const selected = source?.value || br.source;
      if (selected !== 'registry' && [...query].length === 1) {
        el.querySelector('#browse-hint').textContent = t('mods.searchShort');
        if (source) source.value = br.source;
        sort.innerHTML = sortOptions(br.draft, br.source, br.sort);
        return q.focus();
      }
      br.query = query;
      br.source = selected;
      br.sort = sort.value;
      if (br.sort === 'newest' && (query || selected === 'registry')) br.sort = 'updated';
      fetchPage(false);
    };
    el.querySelector('#browse-go')?.addEventListener('click', search);
    q?.addEventListener('compositionstart', () => { q.dataset.composing = 'true'; });
    q?.addEventListener('compositionend', () => { delete q.dataset.composing; });
    q?.addEventListener('input', () => {
      const changed = !!br.draft.trim() !== !!q.value.trim();
      br.draft = q.value;
      el.querySelector('#browse-hint').textContent = '';
      if (changed) sort.innerHTML = sortOptions(br.draft, br.source, br.sort);
    });
    q?.addEventListener('keydown', e => {
      if (e.key === 'Enter' && !e.isComposing && e.keyCode !== 229) search();
    });
    sort?.addEventListener('change', search);
    source?.addEventListener('change', search);
    el.querySelector('#browse-retry')?.addEventListener('click', () => fetchPage(false));
    el.querySelector('#detail-retry')?.addEventListener('click', () => openDetail(detail.item, detail.replace));
    el.querySelector('#browse-more')?.addEventListener('click', () => br.loading || fetchPage(br.page > 0));
    el.querySelectorAll('[data-browse]').forEach((b) => b.addEventListener('click', () => openDetail(br.items[Number(b.dataset.browse)])));
    el.querySelector('#browse-back')?.addEventListener('click', backToResults);
    el.querySelector('#browse-page')?.addEventListener('click', () => api('mods_open_page', { url: (detail.data?.item || detail.item).page_url }).catch((e) => toast(errText(e), 'error')));
    el.querySelectorAll('[data-file]').forEach((b) =>
      b.addEventListener('click', () => {
        const f = detail.data.files.find((x) => x.id === b.dataset.file);
        if (f) return download(f);
      }),
    );
  }

  async function act(fn, okText, nextIndex) {
    const button = el.querySelector('[data-mod] [data-act]:focus');
    const folder = button?.closest('[data-mod]').dataset.mod;
    const action = button?.dataset.act;
    let result;
    busy = true;
    draw();
    try {
      result = await fn();
      if (okText) toast(okText, 'ok');
    } catch (e) {
      toast(errText(e), 'error');
    }
    busy = false;
    await load();
    draw();
    if (closed || !folder) return;
    const cards = [...el.querySelectorAll('[data-mod]')];
    const renamed = typeof result === 'string' ? result : result?.[folder];
    const pos = snap.mods.findIndex(m => m.folder === (renamed || folder));
    const card = cards[pos >= 0 ? pos : Math.min(nextIndex, cards.length - 1)];
    const target = card?.querySelector(`[data-act="${action}"]:enabled`) || card?.querySelector('button:enabled, summary');
    target?.focus();
  }

  function wire(tops) {
    const turnTo = (n) => {
      if (n === tab || busy) return;
      tab = n;
      ctx.help(t(tab === 1 ? 'mods.helpBrowse' : 'mods.help'));
      draw();
      el.querySelector('.tab.active')?.focus();
      if (tab === 1 && browseOn && !detail && !br.loaded && !br.loading) fetchPage(false);
    };
    el.querySelectorAll('[data-tab]').forEach((b) => b.addEventListener('click', () => turnTo(Number(b.dataset.tab))));
    el.querySelectorAll('[data-turn]').forEach((b) => b.addEventListener('click', () => turnTo((tab + 1) % 2)));
    el.querySelectorAll('[data-restore]').forEach(b => b.addEventListener('click', () =>
      act(() => api('mods_switch_all', { target: snap.target, restore: b.dataset.restore === 'true' }))));
    el.querySelector('#mods-folder')?.addEventListener('click', () => api('open_mods_dir', { target: snap.target }).catch((e) => toast(errText(e), 'error')));
    el.querySelector('#mods-add-archive')?.addEventListener('click', () => addFrom('archive'));
    el.querySelector('#mods-add-folder')?.addEventListener('click', () => addFrom('folder'));
    el.querySelector('#mods-to-setup')?.addEventListener('click', () => ctx.go('setup'));
    el.querySelector('#mods-build')?.addEventListener('click', async () => {
      try {
        buildError = '';
        await api('start_setup');
        building = { state: 'running', message: t('mods.buildStarting'), done: 0, total: 0 };
      } catch (e) {
        toast(errText(e), 'error');
      }
      draw();
    });
    el.querySelector('#install-go')?.addEventListener('click', installNow);
    el.querySelectorAll('[data-name]').forEach((n) => n.addEventListener('input', () => {
      preview.candidates[n.dataset.name].typed = n.value;
      nameTyped(Number(n.dataset.name));
    }));
    el.querySelectorAll('[data-pick]').forEach((c) => c.addEventListener('change', () => {
      preview.candidates[c.dataset.pick].include = c.checked;
      c.closest('.install-pick')?.classList.toggle('mod-off', !c.checked);
    }));
    el.querySelector('#install-win')?.addEventListener('change', (e) => {
      preview.win = e.target.checked;
      e.target.parentElement.lastChild.textContent = t(e.target.checked ? 'common.on' : 'common.off');
    });
    el.querySelector('#install-cancel')?.addEventListener('click', () => {
      api('mods_cancel_install', { session: preview.session }).catch(() => {});
      preview = null;
      previewFrom = '';
      draw();
    });
    el.querySelector('#mods-refresh')?.addEventListener('click', async () => {
      await load();
      draw();
    });
    el.querySelectorAll('[data-mod]').forEach((card) => {
      const target = snap.target;
      const folder = card.dataset.mod;
      const m = snap.mods.find((x) => x.folder === folder);
      card.querySelectorAll('[data-act]').forEach((b) =>
        b.addEventListener('click', async () => {
          const a = b.dataset.act;
          const on = !m.off_by_name;
          if (a === 'romfs') return act(() => api('mods_set_parts', { target, folder, romfs: !(m.romfs_on && on), exefs: on ? m.exefs_on : false }));
          if (a === 'exefs') return act(() => api('mods_set_parts', { target, folder, romfs: on ? m.romfs_on : false, exefs: !(m.exefs_on && on) }));
          if (a === 'open') return api('mods_open', { target, folder }).catch((e) => toast(errText(e), 'error'));
          if (a === 'update') return updateMod(m);
          if (a === 'up' || a === 'down') {
            const order = [...tops];
            const i = order.indexOf(folder);
            const j = a === 'up' ? i - 1 : i + 1;
            if (i < 0 || j < 0 || j >= order.length) return;
            [order[i], order[j]] = [order[j], order[i]];
            const ok = await ctx.confirm(t('mods.reorderAsk'), t('common.yes'), t('common.no'));
            if (ok) return act(() => api('mods_reorder', { target, order }), null, snap.mods.findIndex(x => x.folder === tops[j]));
            return;
          }
          if (a === 'delete') {
            const ok = await ctx.confirm(t('mods.deleteAsk', { name: m.name }), t('mods.delete'), t('common.no'));
            if (ok) return act(() => api('mods_delete', { target, folder }), t('mods.deleted', { name: m.name }), snap.mods.indexOf(m));
          }
        }),
      );
    });
  }

  // the Setup run started here (or on the Setup page) reports its progress; at its end the page is read again
  ctx.onSetup(async (p) => {
    if (p.state === 'running') {
      building = p;
      return draw();
    }
    building = null;
    buildError = p.state === 'error' ? p.message || t('mods.buildFailed') : '';
    await load();
    if (p.state === 'done') {
      const left = omitted(setup);
      if (left.length) toast(t('mods.finishedLeft', { list: left.join(', ') }), 'error');
      else toast(t('mods.buildDone'), 'ok');
    }
    draw();
  });

  ctx.onStatus(async (s) => {
    const was = running();
    status = s;
    if (was && !running()) await load();
    draw();
  });
  // leaving the page with an inspected archive drops its staging folder
  ctx.guard(async (closing = false) => {
    if (dl && !closing) {
      await cancelDownload();
      return false;
    }
    if (busy) return false; // an install or a look into an archive is running: stay until it ends
    if (!closing && tab === 1 && detail) {
      backToResults();
      return false;
    }
    if (preview) {
      if (!(await ctx.confirm(t('mods.discardAsk'), t('settings.drop'), t('settings.stay')))) return false;
      await api('mods_cancel_install', { session: preview.session }).catch(() => {});
    }
    closed = true;
    ++ask;
    clearTimeout(nameTimer);
    preview = null;
    if (opTimer) clearInterval(opTimer);
    opTimer = null;
    return true;
  });
  ctx.help(t('mods.help'));
  draw();
  await load();
  draw();
}
