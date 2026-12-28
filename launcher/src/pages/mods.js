import { api, esc, icon, refreshIcons, toast, errText } from '../util.js';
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

export async function render(el, ctx) {
  let snap = null;
  let status = await api('game_status').catch(() => ({ state: 'idle' }));
  let busy = false;
  let error = '';
  let preview = null; // an inspected source waiting for Install (mod_install.rs)
  let setupNeeded = false;
  // Setup's state: code patches and hooks (.ips, .pchtxt, .sites) only reach the game when Setup builds it again, so a mod that has
  // them shows "Needs a build" while the build is not current, and the build can be started from here (the same Setup run).
  let setup = await api('setup_status').catch(() => null);
  let building = setup && setup.progress && setup.progress.state === 'running' ? setup.progress : null;
  const cfg = await api('get_config').catch(() => ({}));
  const browseOn = !!cfg.mods_browse;
  const registry = !!(cfg.mods_registry || '').trim();
  let tab = 0; // 0 installed, 1 browse
  let previewFrom = ''; // the mod a downloaded preview came from (its source is a temporary folder)
  // the Browse tab: one list of results, and the details of one mod over it
  const br = { source: registry ? 'all' : 'gamebanana', sort: 'likes', query: '', items: [], page: 0, more: false, loading: false, loaded: false, regErr: '', gbErr: '' };
  let detail = null; // { item, data, loading, error, replace? }
  let op = null; // a long step under way ('inspect', 'install', 'download'): shown with a progress bar (mods_progress)
  let opTimer = null;
  let lastView = '';
  let dl = null; // { file_id } while a file downloads

  async function load() {
    try {
      snap = await api('mods_list');
      setup = await api('setup_status').catch(() => setup);
      error = '';
    } catch (e) {
      error = errText(e);
    }
  }

  const running = () => status.state === 'running' || status.state === 'building';
  const locked = () => running() || busy || !!building;
  const buildCurrent = () => !setup || setup.complete;
  const needsBuild = (m) => (m.patches || m.sites) && !m.off_by_name && m.exefs_on && !buildCurrent();
  const short = (folder) => {
    const m = snap.mods.find((x) => x.folder === folder);
    return m ? m.name : folder;
  };

  function partsChips(m) {
    const chips = [];
    if (m.off_by_name) chips.push(`<span class="chip warn">${esc(t('mods.offByName'))}</span>`);
    if (m.has_romfs) chips.push(`<span class="chip ${m.romfs_on && !m.off_by_name ? 'ok' : ''}">${icon('layers')}${esc(t('mods.partRomfs'))}</span>`);
    if (m.patches) chips.push(`<span class="chip ${m.exefs_on && !m.off_by_name ? 'ok' : ''}">${icon('file-code')}${esc(t(m.patches === 1 ? 'mods.partPatch' : 'mods.partPatches', { count: m.patches }))}</span>`);
    if (m.dlls) chips.push(`<span class="chip ${m.exefs_on && !m.off_by_name && snap.dll_mods ? 'ok' : 'warn'}">${icon('plug')}${esc(t('mods.partDll'))}</span>`);
    if (m.sites) chips.push(`<span class="chip">${esc(t('mods.partSites'))}</span>`);
    if (needsBuild(m)) chips.push(`<span class="chip warn">${icon('hammer')}${esc(t('mods.needsBuild'))}</span>`);
    if (canUpdate(m) && knownNewer(m)) chips.push(`<span class="chip warn">${icon('refresh-cw')}${esc(t('mods.updateAvailable'))}</span>`);
    return chips.join('');
  }

  // Why Windows would not load a DLL (its error code, from the runtime's ObeliskChamber_mods.json)
  function loadReason(code) {
    if (code === 126) return t('mods.err126');
    if (code === 127) return t('mods.err127');
    if (code === 193) return t('mods.err193');
    return t('mods.errOther', { code });
  }

  const modLine = (warn, ic, text) => `<p class="mod-run ${warn ? 'warn' : 'dim'}">${icon(ic)}<span>${esc(text)}</span></p>`;

  // Why Setup left the mod's code out: its patches by the last Setup's record (which may be about an older copy of the mod while a
  // build is needed, so it is worded that way then), its hooks as the next one will judge them. The rest of the mod is used.
  function leftOutLines(m) {
    if (m.off_by_name || !m.exefs_on) return '';
    const out = [];
    if (m.left_out) out.push(modLine(true, 'circle-x', t(buildCurrent() ? 'mods.leftOut' : 'mods.leftOutLast', { why: m.left_out })));
    if (m.hooks_left_out) out.push(modLine(true, 'circle-x', t('mods.leftOutHooks', { why: m.hooks_left_out })));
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
      if (d.state === 'started') out.push(line(false, 'circle-check', p(d.hooks === 1 ? 'mods.runStartedOne' : 'mods.runStarted', { count: d.hooks })));
      else if (d.state === 'loaded') out.push(line(true, 'circle-alert', p(run.phase === 'started' ? 'mods.runNotStarted' : 'mods.runNotReached')));
      else if (d.state === 'load_error') out.push(line(true, 'circle-x', p('mods.runLoadError', { reason: loadReason(d.error) })));
      else if (d.state === 'not_code_mod') out.push(line(false, 'info', p('mods.runNotCodeMod')));
      else if (d.state === 'declined_early' || d.state === 'declined_init') out.push(line(true, 'circle-alert', p('mods.runDeclined', { code: d.code })));
      if (d.bad_hooks && !run.rebuilt && !m.hooks_left_out) out.push(line(true, 'hammer', p('mods.runBadHooks', { count: d.bad_hooks })));
    }
    const miss = run.missing_sites.find((x) => x.mod === m.folder);
    if (miss && !run.rebuilt && !needsBuild(m) && !m.hooks_left_out) out.push(line(true, 'hammer', t('mods.runMissingSites', { count: miss.count })));
    return out.join('');
  }

  // Update (a mod installed from the Browse tab, at the top of mods/): its GameBanana page is read again; when it has a newer file, that
  // file is downloaded and shown in the install panel, set to replace this folder (mod_install keeps its mod.ini, so its parts stay
  // on or off, and its name keeps its place in the order). A page with several files goes to its Browse details, to pick one there.
  const canUpdate = (m) => browseOn && m.top_level && !!m.gamebanana_id;
  const knownNewer = (m) => br.items.some((i) => gbId(i) === m.gamebanana_id && newer(i, m));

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
    busy = true;
    startOp('download');
    draw();
    let d = null;
    try {
      d = await api('mods_browse_detail', { source: 'gamebanana', id: m.gamebanana_id });
    } catch (e) {
      toast(errText(e), 'error');
    }
    const files = d ? [...d.files].sort((a, b) => (b.added_at || 0) - (a.added_at || 0)) : [];
    // newer than what is installed: by the installed file (source.json file_id) when the page still lists it, else by the date the
    // installed version had (a page's own date also moves when only its text is edited, so it is not used when the file is known)
    const inst = m.source_file_id ? files.find((f) => f.id === m.source_file_id) : null;
    const newerFiles = inst
      ? files.filter((f) => f.id !== inst.id && (f.added_at || 0) > (inst.added_at || 0))
      : m.source_file_id
        ? files.filter((f) => f.id !== m.source_file_id) // the installed file is gone from the page
        : d && d.item.updated_at > (m.source_updated || 0)
          ? files
          : [];
    const newest = newerFiles[0];
    const isNewer = !!newest;
    if (d && !isNewer) toast(t('mods.upToDate', { name: m.name }), 'ok');
    if (d && isNewer && files.length > 1) {
      // Even the only newer file can be another variant. Show all the choices before downloading.
      busy = false;
      endOp();
      tab = 1;
      toast(t('mods.updatePick', { name: m.name }), 'ok');
      detail = { item: d.item, data: d, loading: false, error: '', replace: m.folder };
      return draw();
    }
    if (d && isNewer && newest) {
      try {
        dl = { file_id: newest.id };
        const pv = await api('mods_download', { item: d.item, file: newest });
        preview = updatePreview(pv, m.folder);
        previewFrom = d.item.name;
      } catch (e) {
        toast(errText(e), 'error');
      }
      dl = null;
    }
    busy = false;
    endOp();
    draw();
  }

  function modCard(m, rank, tops) {
    const top = m.top_level;
    const used = !m.off_by_name && ((m.has_romfs && m.romfs_on) || (m.has_exefs && m.exefs_on));
    const pos = tops.indexOf(m.folder);
    const meta = [m.folder, m.author, m.version ? `v${m.version}` : '', size(m.bytes), m.romfs_files ? t('mods.files', { count: m.romfs_files }) : '']
      .filter(Boolean)
      .map(esc)
      .join(' · ');
    const dis = locked() ? 'disabled' : '';
    // off because a parent folder's name starts with - or _: only renaming that folder helps
    const partsDis = dis || (m.off_by_parent ? 'disabled' : '');
    return `
      <div class="card mod-card ${used ? '' : 'mod-off'}" data-mod="${esc(m.folder)}">
        <div class="mod-head">
          ${m.thumb ? `<img class="mod-thumb" src="${esc(m.thumb)}" alt="">` : `<div class="mod-thumb none">${icon('package')}</div>`}
          <div class="mod-title">
            <h3>${used ? `<span class="mod-rank">${rank}</span>` : ''}${esc(m.name)}</h3>
            <div class="chips">${partsChips(m)}</div>
            <div class="faint mod-meta">${meta}</div>
            ${m.description ? `<p class="dim mod-desc">${esc(m.description)}</p>` : ''}
            ${leftOutLines(m)}
            ${runLines(m)}
          </div>
        </div>
        <div class="row wrap">
          ${m.has_romfs ? `<button class="btn" data-act="romfs" data-help="${esc(t(m.off_by_parent ? 'mods.offByParentHint' : 'mods.romfsHint'))}" ${partsDis}>${icon(m.romfs_on && !m.off_by_name ? 'circle-check' : 'circle')}${esc(t('mods.partRomfs'))}</button>` : ''}
          ${m.has_exefs ? `<button class="btn" data-act="exefs" data-help="${esc(t(m.off_by_parent ? 'mods.offByParentHint' : 'mods.exefsHint'))}" ${partsDis}>${icon(m.exefs_on && !m.off_by_name ? 'circle-check' : 'circle')}${esc(t('mods.partExefs'))}</button>` : ''}
          ${top ? `<button class="btn quiet" data-act="up" data-help="${esc(t('mods.upHint'))}" ${dis || pos <= 0 ? 'disabled' : ''}>${icon('arrow-up')}${esc(t('mods.up'))}</button>
          <button class="btn quiet" data-act="down" data-help="${esc(t('mods.downHint'))}" ${dis || pos < 0 || pos >= tops.length - 1 ? 'disabled' : ''}>${icon('arrow-down')}${esc(t('mods.down'))}</button>` : ''}
          ${canUpdate(m) ? `<button class="btn quiet" data-act="update" data-help="${esc(t('mods.updateHint'))}" ${dis || preview ? 'disabled' : ''}>${icon('refresh-cw')}${esc(t(knownNewer(m) ? 'mods.update' : 'mods.checkUpdate'))}</button>` : ''}
          <button class="btn quiet" data-act="open">${icon('folder-open')}${esc(t('mods.open'))}</button>
          <button class="btn quiet" data-act="delete" ${dis}>${icon('trash-2')}${esc(t('mods.delete'))}</button>
        </div>
      </div>`;
  }

  // Code patches and hooks are compiled into ObeliskChamber.exe by Setup: the banner says so and runs that build here.
  function buildBanner() {
    if (building) {
      const pct = building.total ? Math.floor((100 * building.done) / building.total) : null;
      return `<div class="card"><h2>${icon('hammer')}${esc(t('mods.building'))}</h2><p class="dim">${esc(building.message || '')}</p>
        <progress max="100" ${pct === null ? '' : `value="${pct}"`}></progress></div>`;
    }
    const need = snap.mods.filter(needsBuild);
    if (!need.length && !setupNeeded) return '';
    if (buildCurrent() && !setupNeeded) return '';
    return `<div class="banner warn">${icon('hammer')}<div><strong>${esc(t('mods.buildNeeded'))}</strong> ${esc(t('mods.buildNeededRest', { list: need.map((m) => m.name).join(', ') }))}</div>
      <span class="row"><button class="btn primary" id="mods-build" ${running() || busy ? 'disabled' : ''}>${icon('hammer')}${esc(t('mods.buildNow'))}</button>
      <button class="btn quiet" id="mods-to-setup">${esc(t('mods.openSetup'))}</button></span></div>`;
  }

  function installCard() {
    if (!preview) return '';
    const rows = preview.candidates
      .map(
        (c, i) => `<div class="field install-pick${c.inside != null ? ' mod-off' : ''}" data-i="${i}">
          <label class="pick-check"><input type="checkbox" data-pick="${i}" ${c.inside != null ? '' : 'checked'}>${esc(t('mods.installThis'))}</label>
          <div class="install-name">
            <input type="text" data-name="${i}" value="${esc(c.name)}" maxlength="100" aria-label="${esc(t('mods.installName'))}">
            <div class="chips">
              ${c.has_romfs ? `<span class="chip">${icon('layers')}${esc(t('mods.partRomfs'))}</span>` : ''}
              ${c.patches ? `<span class="chip">${icon('file-code')}${esc(t(c.patches === 1 ? 'mods.partPatch' : 'mods.partPatches', { count: c.patches }))}</span>` : ''}
              ${c.dlls ? `<span class="chip">${icon('plug')}${esc(t('mods.partDll'))}</span>` : ''}
              <span class="chip">${esc(size(c.bytes))}</span>
              <span class="chip warn" data-replaces="${i}" ${c.exists ? '' : 'hidden'}>${esc(t('mods.installReplaces'))}</span>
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
      <div class="card install-card">
        <h2>${icon('download')}${esc(t('mods.installTitle'))}</h2>
        <div class="path">${esc(previewFrom || preview.source)}</div>
        <p class="dim">${esc(t(outer.length === 1 ? 'mods.installFoundOne' : 'mods.installFoundMany', { count: outer.length }))}</p>
        <div class="fields">${rows}</div>
        <div class="field" data-help="${esc(t('mods.installWinHint'))}"><label class="name">${esc(t('mods.installWin'))}</label><div class="control"><label class="switch"><input type="checkbox" id="install-win">${esc(t('common.off'))}</label></div></div>
        <div class="row"><button class="btn primary" id="install-go" ${busy ? 'disabled' : ''}>${icon('download')}${esc(t('mods.install'))}</button>
          <button class="btn quiet" id="install-cancel" ${busy ? 'disabled' : ''}>${esc(t('common.cancel'))}</button></div>
      </div>`;
  }

  async function addFrom(kind) {
    const path = await api(kind === 'archive' ? 'mods_pick_archive' : 'mods_pick_folder').catch((e) => (toast(errText(e), 'error'), null));
    if (!path) return;
    busy = true;
    startOp(kind === 'archive' ? 'inspect' : 'folder');
    draw();
    try {
      preview = await api('mods_inspect', { path });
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
      const taken = await api('mods_install_replaces', { picks: [{ rel: c.rel, name }] }).catch(() => null);
      const chip = el.querySelector(`[data-replaces="${i}"]`);
      if (taken && chip && preview === pv && typedName(c, i) === name) chip.hidden = !taken[0];
    }, 250);
  }

  async function installNow() {
    const pv = preview;
    const chosen = pv.candidates.map((c, i) => ({ c, i })).filter(({ i }) => el.querySelector(`[data-pick="${i}"]`)?.checked);
    const picks = chosen.map(({ c, i }) => ({ rel: c.rel, name: typedName(c, i), replace: false }));
    if (!picks.length) return toast(t('mods.installNone'), 'error');
    const win = !!el.querySelector('#install-win')?.checked;
    const session = pv.session;
    // An installed mod is replaced only when the player knows: the name suggested for it says so from the start; a name typed since is
    // asked about here (mod_install.rs refuses it otherwise).
    const taken = await api('mods_install_replaces', { picks }).catch(() => null);
    if (preview !== pv || busy) return;
    if (taken) {
      const asked = taken.filter((old, k) => old && !(chosen[k].c.exists && chosen[k].c.name === picks[k].name));
      if (asked.length && !(await ctx.confirm(t('mods.installReplaceAsk', { list: asked.join(', ') }), t('mods.installReplaceYes'), t('common.no')))) return;
      if (preview !== pv || busy) return;
      picks.forEach((p, k) => (p.replace = !!taken[k]));
    }
    busy = true;
    startOp('install');
    draw();
    try {
      const r = await api('mods_install', { session, picks, win });
      toast(t(r.replaced ? 'mods.installedReplaced' : 'mods.installed', { list: r.names.join(', ') }), 'ok');
      if (r.note) toast(r.note, 'error');
      if (r.needs_setup) setupNeeded = true;
      preview = null;
      previewFrom = '';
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
        const used = !m.off_by_name && ((m.has_romfs && m.romfs_on) || (m.has_exefs && m.exefs_on));
        return modCard(m, used ? ++rank : 0, tops);
      })
      .join('');
  }

  function clashesCard() {
    if (!snap.clashes.length) return '';
    return `
      <div class="card">
        <h2>${icon('triangle-alert')}${esc(t('mods.clashes'))}</h2>
        <p class="dim">${esc(t(snap.priority === 'first' ? 'mods.clashesFirst' : 'mods.clashesLast'))}</p>
        ${snap.clashes
          .map(
            (c) => `<details class="clash"><summary>${esc(t(c.files === 1 ? 'mods.clashOne' : 'mods.clashMany', { winner: short(c.winner), loser: short(c.loser), count: c.files }))}</summary>
              <ul class="notes">${c.examples.map((p) => `<li><code>${esc(p)}</code></li>`).join('')}${c.files > c.examples.length ? `<li class="faint">${esc(t('mods.andMore', { count: c.files - c.examples.length }))}</li>` : ''}</ul></details>`,
          )
          .join('')}
      </div>`;
  }

  function draw() {
    if (!snap) {
      el.innerHTML = `<div class="page">${error ? `<div class="banner danger">${icon('circle-x')}<div>${esc(error)}</div></div>` : `<p class="dim">${icon('loader-circle', 'spin')}${esc(t('mods.reading'))}</p>`}</div>`;
      refreshIcons();
      return;
    }
    const tops = snap.mods.filter((m) => m.top_level).map((m) => m.folder);
    // the redraw replaces the scroll area: keep where the player had scrolled to (a new tab or view starts at the top)
    const view = `${tab}:${detail ? detail.item.id : ''}`;
    const keep = view === lastView ? el.querySelector('.page-scroll')?.scrollTop || 0 : 0;
    lastView = view;
    el.innerHTML = `
      <div class="page">
        ${browseOn ? tabsBar() : ''}
        <div class="page-scroll">
          ${error ? `<div class="banner danger">${icon('circle-x')}<div>${esc(error)}</div></div>` : ''}
          ${running() ? `<div class="banner warn">${icon('triangle-alert')}<div>${esc(t('mods.gameRunning'))}</div></div>` : ''}
          ${workCard()}
          ${tab === 1 ? browseView() : installedView(tops)}
        </div>
      </div>`;
    refreshIcons();
    const sc = el.querySelector('.page-scroll');
    if (sc && keep) sc.scrollTop = keep;
    wire(tops);
    if (tab === 1) wireBrowse();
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
    const v = { done: size(p.done), total: size(p.total) };
    if (p.stage === 'download') return t('mods.stageDownload', v);
    if (p.stage === 'unpack') return t(p.total ? 'mods.stageUnpack' : 'mods.stageUnpackSome', v);
    return t('mods.stageInstall', v);
  }

  function workCard() {
    if (!op) return '';
    const p = lastProgress;
    const pct = p && p.total ? Math.min(100, Math.floor((100 * p.done) / p.total)) : null;
    return `<div class="card work-card"><h2>${icon('loader-circle', 'spin')}<span id="op-text">${esc(progressText(p))}</span></h2>
      <progress id="op-progress" max="100" ${pct === null ? '' : `value="${pct}"`}></progress></div>`;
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
        .map((n, i) => `<button class="tab ${i === tab ? 'active' : ''}" role="tab" tabindex="-1" data-tab="${i}" aria-selected="${i === tab}">${esc(n)}</button>`)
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
        <div class="card">
          <h2>${icon('package')}${esc(t('mods.title'))}</h2>
          <div class="row wrap"><button class="btn primary" id="mods-add-archive" data-help="${esc(t('mods.addArchiveHint'))}" ${locked() || preview ? 'disabled' : ''}>${icon('file-archive')}${esc(t('mods.addArchive'))}</button>
            <button class="btn" id="mods-add-folder" data-help="${esc(t('mods.addFolderHint'))}" ${locked() || preview ? 'disabled' : ''}>${icon('folder-search')}${esc(t('mods.addFolder'))}</button>
            <button class="btn" id="mods-folder">${icon('folder-open')}${esc(t('mods.openFolder'))}</button>
            <button class="btn quiet" id="mods-refresh">${icon('refresh-cw')}${esc(t('mods.refresh'))}</button></div>
          <p class="dim">${esc(introText(patches))}</p>
          ${patches ? `<div class="banner info">${icon('hammer')}<div>${esc(t('mods.patchesNote'))}</div></div>` : ''}
          ${snap.mods.some((m) => m.dlls) && !snap.dll_mods ? `<div class="banner warn">${icon('plug')}<div>${esc(t('mods.dllOff'))}</div></div>` : ''}
        </div>
        ${buildBanner()}
        ${installCard()}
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
    return `
      <div class="card mod-card">
        <div class="mod-head">
          ${i.thumbnail_url ? `<img class="mod-thumb" src="${esc(i.thumbnail_url)}" alt="" loading="lazy">` : `<div class="mod-thumb none">${icon('package')}</div>`}
          <div class="mod-title">
            <h3>${esc(i.name)}</h3>
            <div class="chips">${itemChips(i)}</div>
            <div class="faint mod-meta">${meta}</div>
            ${i.summary ? `<p class="dim mod-desc">${esc(i.summary)}</p>` : ''}
          </div>
        </div>
        <div class="row wrap"><button class="btn" data-browse="${n}">${icon('info')}${esc(t('mods.details'))}</button></div>
      </div>`;
  }

  function browseView() {
    if (detail) return detailView();
    const sources = registry ? ['all', 'registry', 'gamebanana'] : ['gamebanana'];
    const errs = [br.regErr && t('mods.registryError', { error: br.regErr }), br.gbErr && t('mods.gamebananaError', { error: br.gbErr })].filter(Boolean);
    return `
      <div class="banner warn">${icon('triangle-alert')}<div>${esc(t('mods.browseCompat'))}</div></div>
      <div class="card">
        <h2>${icon('globe')}${esc(t('mods.browseTitle'))}</h2>
        <div class="row wrap browse-bar">
          <input type="text" id="browse-q" enterkeyhint="search" maxlength="100" value="${esc(br.query)}" placeholder="${esc(t('mods.searchPlaceholder'))}" aria-label="${esc(t('mods.search'))}">
          <button class="btn primary" id="browse-go" ${br.loading ? 'disabled' : ''}>${icon('search')}${esc(t('mods.search'))}</button>
          <select id="browse-sort" ${br.loading ? 'disabled' : ''} aria-label="${esc(t('mods.sort'))}">${SORTS.map((s) => `<option value="${s}" ${s === br.sort ? 'selected' : ''}>${esc(t(`mods.sort.${s}`))}</option>`).join('')}</select>
          ${sources.length > 1 ? `<select id="browse-source" ${br.loading ? 'disabled' : ''} aria-label="${esc(t('mods.source'))}">${sources.map((s) => `<option value="${s}" ${s === br.source ? 'selected' : ''}>${esc(t(`mods.source.${s}`))}</option>`).join('')}</select>` : ''}
        </div>
      </div>
      ${errs.map((e) => `<div class="banner danger">${icon('wifi-off')}<div>${esc(e)}</div></div>`).join('')}
      ${br.items.map(browseCard).join('')}
      ${br.loading && !br.items.length ? `<p class="dim">${icon('loader-circle', 'spin')}${esc(t('mods.browseLoading'))}</p>` : ''}
      ${!br.loading && br.loaded && !br.items.length && !errs.length ? `<div class="card"><p class="dim">${esc(t('mods.browseNone'))}</p></div>` : ''}
      ${br.items.length && (br.loading || br.more || (br.gbErr && br.page > 0)) ? `<div class="row"><button class="btn" id="browse-more" aria-busy="${br.loading}">${br.loading ? icon('loader-circle', 'spin') : icon('chevrons-down')}${esc(t(br.loading ? 'mods.browseLoading' : br.gbErr ? 'mods.browseRetry' : 'mods.browseMore'))}</button></div>` : ''}`;
  }

  function detailView() {
    const i = detail.item;
    const d = detail.data;
    const m = installedOf(i);
    const blocked = locked() || !!preview;
    const files = d
      ? d.files
          .map(
            (f) => `<div class="field browse-file">
              <div class="install-name"><strong>${esc(f.name)}</strong>
                <div class="faint mod-meta">${[size(f.size_bytes || 0), day(f.added_at)].filter(Boolean).map(esc).join(' · ')}</div>
                ${f.description ? `<p class="dim mod-desc">${esc(f.description)}</p>` : ''}
</div>
              <div class="control"><button class="btn primary" data-file="${esc(f.id)}" ${blocked || dl ? 'disabled' : ''}>${icon('download')}${esc(t(m ? 'mods.downloadReplace' : 'mods.downloadInstall'))}</button></div>
            </div>`,
          )
          .join('')
      : '';
    return `
      <div class="row"><button class="btn quiet" id="browse-back" ${dl ? 'disabled' : ''}>${icon('arrow-left')}${esc(t('mods.back'))}</button></div>
      <div class="card mod-card">
        <div class="mod-head">
          ${i.thumbnail_url ? `<img class="mod-thumb" src="${esc(i.thumbnail_url)}" alt="">` : `<div class="mod-thumb none">${icon('package')}</div>`}
          <div class="mod-title">
            <h3>${esc(i.name)}</h3>
            <div class="chips">${itemChips(i)}</div>
            <div class="faint mod-meta">${[i.author, i.version ? `v${i.version}` : '', day(i.updated_at)].filter(Boolean).map(esc).join(' · ')}</div>
          </div>
        </div>
        <div class="row wrap">${i.page_url ? `<button class="btn quiet" id="browse-page">${icon('external-link')}${esc(t('mods.openPage'))}</button>` : ''}</div>
        ${detail.loading ? `<p class="dim">${icon('loader-circle', 'spin')}${esc(t('mods.browseLoading'))}</p>` : ''}
        ${detail.error ? `<div class="banner danger">${icon('circle-x')}<div>${esc(detail.error)}</div></div>` : ''}
        ${d && d.description ? `<p class="mod-long">${esc(d.description)}</p>` : ''}
        ${d && d.screenshots.length ? `<div class="mod-shots">${d.screenshots.map((u) => `<img src="${esc(u)}" alt="" loading="lazy">`).join('')}</div>` : ''}
      </div>
      ${
        d
          ? `<div class="card"><h2>${icon('file-archive')}${esc(t('mods.filesTitle'))}</h2>
              ${preview ? `<div class="banner info">${icon('info')}<div>${esc(t('mods.installPending'))}</div></div>` : ''}
              <p class="dim">${esc(t('mods.downloadNote'))}</p>
              <div class="fields">${files || `<p class="dim">${esc(t('mods.noFiles'))}</p>`}</div></div>`
          : ''
      }`;
  }

  let firstNew = -1; // the first card a Load more added: it takes the focus, so the list stays where it was
  let ask = 0; // the newest list request: an answer to an older one (another search, sort or source) is dropped
  async function fetchPage(next) {
    const mine = ++ask;
    br.loading = true;
    if (!next) {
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
      firstNew = next ? (fresh.length ? br.items.length : br.items.length - 1) : -1;
      br.items = next ? [...br.items, ...fresh] : fresh;
      br.more = r.has_more;
      br.regErr = r.registry_error || '';
      br.gbErr = r.gamebanana_error || '';
      if (!r.gamebanana_error) br.page = page;
    } catch (e) {
      if (mine !== ask) return;
      br.gbErr = errText(e);
    }
    br.loading = false;
    br.loaded = true;
    draw();
    if (firstNew >= 0) {
      const card = el.querySelector(`[data-browse="${firstNew}"]`);
      card?.focus({ preventScroll: true });
      card?.scrollIntoView({ block: 'nearest' }); // only moves the list when that card is out of view
    }
    firstNew = -1;
  }

  async function openDetail(i) {
    detail = { item: i, data: null, loading: true, error: '' };
    draw();
    const shown = detail;
    try {
      shown.data = await api('mods_browse_detail', { source: i.source, id: i.id });
    } catch (e) {
      shown.error = errText(e);
    }
    shown.loading = false;
    if (detail === shown) draw(); // not if the player went back (or opened another mod) meanwhile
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
    const { item, replace } = detail;
    dl = { file_id: f.id };
    busy = true;
    startOp('download');
    draw();
    try {
      const pv = await api('mods_download', { item, file: f });
      preview = updatePreview(pv, updateFolder(item, replace));
      previewFrom = item.name;
      tab = 0; // the install panel is on the Installed tab
      ctx.help(t('mods.help'));
    } catch (e) {
      toast(errText(e), 'error');
    }
    dl = null;
    busy = false;
    endOp();
    draw();
  }


  function wireBrowse() {
    const q = el.querySelector('#browse-q');
    const search = () => {
      br.query = q ? q.value.trim() : '';
      fetchPage(false);
    };
    el.querySelector('#browse-go')?.addEventListener('click', search);
    q?.addEventListener('keydown', (e) => {
      if (e.key === 'Enter') search();
    });
    el.querySelector('#browse-sort')?.addEventListener('change', (e) => {
      br.sort = e.target.value;
      fetchPage(false);
    });
    el.querySelector('#browse-source')?.addEventListener('change', (e) => {
      br.source = e.target.value;
      fetchPage(false);
    });
    el.querySelector('#browse-more')?.addEventListener('click', () => br.loading || fetchPage(br.page > 0));
    el.querySelectorAll('[data-browse]').forEach((b) => b.addEventListener('click', () => openDetail(br.items[Number(b.dataset.browse)])));
    el.querySelector('#browse-back')?.addEventListener('click', () => {
      detail = null;
      draw();
    });
    el.querySelector('#browse-page')?.addEventListener('click', () => api('mods_open_page', { url: detail.item.page_url }).catch((e) => toast(errText(e), 'error')));
    el.querySelectorAll('[data-file]').forEach((b) =>
      b.addEventListener('click', () => {
        const f = detail.data.files.find((x) => x.id === b.dataset.file);
        if (f) download(f);
      }),
    );
  }

  async function act(fn, okText) {
    busy = true;
    draw();
    try {
      await fn();
      if (okText) toast(okText, 'ok');
    } catch (e) {
      toast(errText(e), 'error');
    }
    busy = false;
    await load();
    draw();
  }

  function wire(tops) {
    const turnTo = (n) => {
      if (n === tab || busy) return;
      tab = n;
      ctx.help(t(tab === 1 ? 'mods.helpBrowse' : 'mods.help'));
      draw();
      if (tab === 1 && !br.loaded && !br.loading) fetchPage(false);
    };
    el.querySelectorAll('[data-tab]').forEach((b) => b.addEventListener('click', () => turnTo(Number(b.dataset.tab))));
    el.querySelectorAll('[data-turn]').forEach((b) => b.addEventListener('click', () => turnTo((tab + 1) % 2)));
    el.querySelector('#mods-folder')?.addEventListener('click', () => api('open_mods_dir').catch((e) => toast(errText(e), 'error')));
    el.querySelector('#mods-add-archive')?.addEventListener('click', () => addFrom('archive'));
    el.querySelector('#mods-add-folder')?.addEventListener('click', () => addFrom('folder'));
    el.querySelector('#mods-to-setup')?.addEventListener('click', () => ctx.go('setup'));
    el.querySelector('#mods-build')?.addEventListener('click', async () => {
      try {
        await api('start_setup');
        building = { state: 'running', message: t('mods.buildStarting'), done: 0, total: 0 };
      } catch (e) {
        toast(errText(e), 'error');
      }
      draw();
    });
    el.querySelector('#install-go')?.addEventListener('click', installNow);
    el.querySelectorAll('[data-name]').forEach((n) => n.addEventListener('input', () => nameTyped(Number(n.dataset.name))));
    el.querySelectorAll('[data-pick]').forEach((c) => c.addEventListener('change', () => c.closest('.install-pick')?.classList.toggle('mod-off', !c.checked)));
    el.querySelector('#install-win')?.addEventListener('change', (e) => {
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
      const folder = card.dataset.mod;
      const m = snap.mods.find((x) => x.folder === folder);
      card.querySelectorAll('[data-act]').forEach((b) =>
        b.addEventListener('click', async () => {
          const a = b.dataset.act;
          const on = !m.off_by_name;
          if (a === 'romfs') return act(() => api('mods_set_parts', { folder, romfs: !(m.romfs_on && on), exefs: on ? m.exefs_on : false }));
          if (a === 'exefs') return act(() => api('mods_set_parts', { folder, romfs: on ? m.romfs_on : false, exefs: !(m.exefs_on && on) }));
          if (a === 'open') return api('mods_open', { folder }).catch((e) => toast(errText(e), 'error'));
          if (a === 'update') return updateMod(m);
          if (a === 'up' || a === 'down') {
            const order = [...tops];
            const i = order.indexOf(folder);
            const j = a === 'up' ? i - 1 : i + 1;
            if (i < 0 || j < 0 || j >= order.length) return;
            [order[i], order[j]] = [order[j], order[i]];
            const ok = await ctx.confirm(t('mods.reorderAsk'), t('common.yes'), t('common.no'));
            if (ok) return act(() => api('mods_reorder', { order }));
            return;
          }
          if (a === 'delete') {
            const ok = await ctx.confirm(t('mods.deleteAsk', { name: m.name }), t('mods.delete'), t('common.no'));
            if (ok) return act(() => api('mods_delete', { folder }), t('mods.deleted', { name: m.name }));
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
    if (p.state === 'done') {
      setupNeeded = false;
      toast(t('mods.buildDone'), 'ok');
    } else if (p.state === 'error') toast(p.message || t('mods.buildFailed'), 'error');
    await load();
    draw();
  });

  ctx.onStatus(async (s) => {
    const was = running();
    status = s;
    if (was && !running()) await load();
    draw();
  });
  // leaving the page with an inspected archive drops its staging folder
  ctx.guard(async () => {
    if (busy) return false; // an install or a look into an archive is running: stay until it ends
    if (preview) api('mods_cancel_install', { session: preview.session }).catch(() => {});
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
