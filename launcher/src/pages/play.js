import { api, esc, icon, refreshIcons, toast, errText } from '../util.js';
import { makeBugReport } from '../bugreport.js';
import { t } from '../i18n.js';
import { statusText, stepTitle } from '../rusttext.js';
import { groupButtons, resultText } from './mods.js';
import { countOn } from '../experimental.js';

const hex = (c) => '0x' + (c >>> 0).toString(16).toUpperCase().padStart(8, '0');

export function gameFilesLabel(chosen) {
  const version = chosen.game_version || chosen.version;
  if (version) return t('common.update', { version });
  if (chosen.kind === 'base') return t('common.baseGame');
  return t(chosen.kind === 'patch' || chosen.patch ? 'setup.patchDump' : 'common.folder');
}

function statusChip(s) {
  if (s.state === 'building') return `<span class="chip warn">${icon('loader-circle', 'spin')}${esc(t('play.building'))}</span>`;
  if (s.state === 'running') return `<span class="chip warn">${icon('loader-circle', 'spin')}${esc(t('play.running'))}</span>`;
  if (s.state === 'exited') {
    const code = s.code === null || s.code === undefined ? t('play.noExitCode') : t('play.codeWithHex', { code: s.code, hex: hex(s.code) });
    return s.crashed
      ? `<span class="chip danger">${icon('circle-alert')}${esc(t('play.crashed', { code }))}</span>`
      : `<span class="chip ok">${icon('circle-check')}${esc(t('play.exited', { code }))}</span>`;
  }
  return `<span class="chip">${esc(t('play.ready'))}</span>`;
}

/* The line a run ends with comes from play.rs in English; rusttext.js translates it. */
const statusMsg = (s) => statusText(s);

/* The pipeline build before play (pipelines.rs, S1): its progress and the Skip button. */
function buildHtml(s) {
  if (s.state !== 'building') return '';
  const pct = s.total ? Math.min(100, Math.round((100 * s.done) / s.total)) : 0;
  return `
    <div class="card">
      <h2>${icon('loader-circle', 'spin')}${esc(t('play.buildTitle'))}<span class="grow"></span><button class="btn" id="skip-build">${esc(t('play.buildSkip'))}</button></h2>
      <p class="dim">${esc(statusMsg(s))}</p>
      <progress max="100" ${s.total ? `value="${pct}"` : ''}></progress>
      <p class="faint">${esc(t('play.buildHint'))}</p>
    </div>`;
}

function reportHtml(s) {
  if (s.state !== 'exited') return '';
  const files = s.files.filter((f) => s.crashed || f.name === 'ObeliskChamber.log');
  return `
    <div class="card">
      <h2>${icon(s.crashed ? 'circle-alert' : 'file-text')}${esc(t(s.crashed ? 'play.reportCrashed' : 'play.reportClean'))}</h2>
      <p class="dim">${esc(statusMsg(s))}</p>
      ${files.length ? `<div class="row wrap" style="margin-top: var(--space-4)">${files
        .map((f) => `<button class="btn" data-open="${esc(f.name)}">${icon('file-text')}${esc(f.name)}${f.fresh && f.name !== 'ObeliskChamber.log' ? esc(t('play.fileNew')) : ''}</button>`)
        .join('')}</div>` : ''}
      ${s.crashed ? `<div class="row" style="margin-top: var(--space-4)"><button class="btn" id="bug-report" data-help="${esc(t('about.report.text'))}">${icon('archive')}${esc(t('about.report.make'))}</button></div>` : ''}
    </div>`;
}

const when = (secs) => (secs ? new Date(secs * 1000).toLocaleString() : '');
const mb = (b) => (b >= 1024 ** 2 ? `${(b / 1024 ** 2).toFixed(1)} MB` : `${Math.max(1, Math.round(b / 1024))} KB`);

/* Saves (saves.rs): the save folder, its backups in save-backups/, and Back up now, Restore, Import. */
function savesHtml(sv, running, busy) {
  if (!sv) return '';
  const dis = !sv.prepared || running || busy ? 'disabled' : '';
  const last = sv.backups[0];
  const opts = sv.backups
    .map((b) => `<option value="${esc(b.name)}">${esc(when(b.made_at))} · ${esc(t(`play.saves.reason.${b.reason}`))} · ${esc(t('play.saves.files', { count: b.files, size: mb(b.bytes) }))}</option>`)
    .join('');
  return `
    <details id="save-tools"><summary id="show-saves">${esc(t('play.manage'))}</summary>
      <div class="stack">
      <dl class="kv">
        <dt>${esc(t('play.saves.folder'))}</dt>
        <dd>${sv.root ? `<div class="path">${esc(sv.root)}</div>${sv.root_exists ? '' : `<span class="faint">${esc(t('play.saves.none'))}</span>`}` : `<span class="faint">${esc(t('play.saves.unknown'))}</span>`}</dd>
        <dt>${esc(t('play.saves.last'))}</dt>
        <dd>${last ? esc(`${when(last.made_at)} · ${t(`play.saves.reason.${last.reason}`)}`) : `<span class="faint">${esc(t('play.saves.noBackups'))}</span>`}</dd>
      </dl>
      <div class="row wrap">
        <button class="btn" id="saves-backup" data-help="${esc(t('play.saves.backupHint'))}" ${dis || !sv.root_exists ? 'disabled' : ''}>${icon('archive')}${esc(t('play.saves.backup'))}</button>
        <button class="btn" id="saves-open" ${sv.backups.length ? '' : 'disabled'}>${icon('folder-open')}${esc(t('play.saves.open'))}</button>
        <button class="btn" id="saves-import" data-help="${esc(t('play.saves.importHint'))}" ${dis || !sv.root ? 'disabled' : ''}>${icon('download')}${esc(t('play.saves.import'))}</button>
      </div>
      ${sv.backups.length ? `<div class="row wrap">
        <select id="saves-pick" aria-label="${esc(t('play.saves.pick'))}" ${dis}>${opts}</select>
      </div><div class="row">
        <button class="btn" id="saves-restore" data-help="${esc(t('play.saves.restoreHint'))}" ${dis}>${icon('history')}${esc(t('play.saves.restore'))}</button>
      </div>` : ''}
      ${!sv.prepared ? `<p class="dim">${esc(t('play.saves.setupFirst'))}</p>` : ''}
      ${sv.elsewhere ? `<div class="banner info">${icon('info')}<div>${esc(t('play.saves.elsewhere', { path: sv.elsewhere }))}</div></div>` : ''}
      <p class="faint">${esc(t('play.saves.note'))}</p>
      </div>
    </details>`;
}

export function showRecovery(status, run) {
  if (!status.mods_dir || !(status.crashed || status.state === 'running')) return false;
  if (!status.run || run?.run !== status.run) run = null;
  if (status.state === 'running' && run?.phase === 'started') return false;
  return !!(status.player_mods || run?.active || run?.dlls?.some(d => d.edits_remain));
}

export async function render(el, ctx) {
  let [cfg, ov] = await Promise.all([api('get_config'), api('get_overview')]);
  let setup = ov.repo_ok ? await api('setup_status') : null;
  const report = cfg.dump_dir && ov.repo_ok ? await api('validate_dump', { path: cfg.dump_dir }) : null;
  const chosen = report && report.chosen;
  let status = await api('game_status');
  // Linux: ObeliskChamber.exe as a non-Steam game (steam.rs)
  let steam = await api('steam_status').catch(() => ({ available: false }));
  let addingSteam = false;
  let saves = ov.repo_ok ? await api('saves_info').catch(() => null) : null;
  let savesBusy = false;
  let launchError = '';
  let lastRun = null;
  let poll, closed = false, changingMods = false, checking = false;
  let failedMods = status.crashed && status.mods_dir ? await api('mods_list').catch(() => null) : null;
  ctx.guard(() => { if (changingMods || checking) return false; closed = true; clearTimeout(poll); return true; });

  function recovery() {
    const run = status.run && lastRun?.run === status.run ? lastRun : null;
    const notes = (run?.dlls || []).filter(d => d.edits_remain).map(d => t('mods.editsRemain', { dll: d.dll }));
    if (!showRecovery(status, run)) return notes.map(n => `<div class="banner warn">${esc(n)}</div>`).join('');
    if (run?.active && status.state === 'running') notes.unshift(t('play.modLead', run.active));
    return `<div class="card">
      <h2>${esc(t('play.recoverMods'))}</h2>
      <p class="dim">${esc(notes.join(' '))}</p>
      <p>${esc(t('play.recoverSteps'))}</p><div class="path">${esc(status.mods_dir)}</div>
      <div class="row wrap">
        <button class="btn" id="recover-folder">${esc(t('play.openModsFolder'))}</button>
        ${status.crashed && failedMods?.mods_dir === status.mods_dir ? groupButtons(failedMods, changingMods) : ''}
        <button class="btn" id="recover-mods">${esc(t('mods.title'))}</button>
        <button class="btn" id="recover-setup">${esc(t('play.openSetup'))}</button>
      </div></div>`;
  }

  async function showLead() {
    clearTimeout(poll);
    const start = status;
    if (closed || !start.mods_dir || !start.run || !(start.crashed || start.state === 'running')) return;
    const run = await api('run_mods').catch(() => null);
    if (closed || start !== status) return;
    if (run && run.run === start.run && JSON.stringify(run) !== JSON.stringify(lastRun)) {
      lastRun = run;
      draw();
      return;
    }
    if (start.state === 'running' && run?.phase !== 'started') poll = setTimeout(showLead, 2000);
  }

  // Experimental features turned on (settings Experimental tab): a chip by the install title says how many.
  const expOn = ov.repo_ok ? await api('read_settings').then((d) => countOn(d.game || {})).catch(() => 0) : 0;
  async function savesAct(fn, okText) {
    savesBusy = true;
    draw();
    try {
      const r = await fn();
      if (r !== false) toast(okText(r), 'ok');
    } catch (e) {
      toast(errText(e), 'error');
    }
    saves = await api('saves_info').catch(() => saves);
    savesBusy = false;
    draw();
  }

  async function start(command, args) {
    if (checking) return;
    launchError = '';
    checking = true;
    draw();
    try {
      await api(command, args);
    } catch (e) {
      launchError = errText(e);
      setup = await api('setup_status').catch(() => setup);
    } finally {
      checking = false;
      draw();
    }
  }

  function draw() {
    if (closed) return;
    const running = checking || status.state === 'running' || status.state === 'building';
    const problems = [];
    if (!ov.repo_ok) problems.push(t('play.problemRepo'));
    else if (!cfg.dump_dir) problems.push(t('play.problemNoDump'));
    else if (!chosen) problems.push(t('play.problemBadDump', { path: cfg.dump_dir, errors: report.errors.join(' ') }));
    else if (!setup.complete && ov.exe_gone && setup.progress.state !== 'running') problems.push(t('play.exeGone'));
    else if (!setup.complete) problems.push(t(setup.progress.state === 'running' ? 'play.problemSetupRunning' : 'play.problemSetupUnfinished'));
    const ready = problems.length === 0;
    const left = setup ? setup.steps.filter((x) => x.state !== 'done').map((x) => stepTitle(x)) : [];

    // The title list's Play entry starts the game (main.js clicks #play below); this page is the state of the install beside it.
    const open = [...el.querySelectorAll('details[open]')].map(d => d.id);
    const selectedBackup = el.querySelector('#saves-pick')?.value;
    const last = saves?.backups[0];
    ctx.title({ ready, running });
    el.innerHTML = `
      <div class="page">
        ${problems.map((p) => `<div class="banner danger">${icon('circle-x')}<div>${esc(p)}</div></div>`).join('')}
        ${ov.not_writable ? `<div class="banner danger">${icon('circle-x')}<div>${esc(t('common.notWritable', { path: ov.game_dir }))}</div></div>` : ''}

        <button id="play" tabindex="-1" hidden ${ready && !running ? '' : 'disabled'}></button>
        ${checking ? `<div class="banner info">${esc(t('play.checking'))}</div>` : ''}
        ${launchError ? `<div class="banner danger" role="alert">${esc(launchError)}</div>` : ''}
        ${saves?.auto_error ? `<div class="banner warn">${esc(t('play.saves.autoFailed', { error: saves.auto_error }))}</div>` : ''}
        ${buildHtml(status)}
        ${reportHtml(status)}
        ${recovery()}
        ${(setup?.mod_results || []).filter(r => r.status !== 'applied' || r.notes.length)
          .map(r => `<div class="banner warn"><div><strong>${esc(r.mod)}</strong> ${esc(resultText(r))}</div></div>`).join('')}

        <div class="card launch-summary">
          <h2>${icon(ready ? 'circle-check' : 'hammer')}${esc(t(ready && !running ? 'play.readyToPlay' : 'play.install'))}${running || status.state === 'exited' ? statusChip(status) : ''}${expOn ? `<button class="chip warn" id="exp-chip" data-help="${esc(t('play.expOnHint'))}">${icon('flask-conical')}${esc(expOn === 1 ? t('play.expOnOne') : t('play.expOn', { count: expOn }))}</button>` : ''}<span class="grow"></span>${problems.length && ov.repo_ok ? `<button class="btn primary" id="to-setup">${icon(chosen ? 'hammer' : 'folder-open')}${esc(t(chosen ? 'play.openSetup' : 'play.chooseFiles'))}</button>` : ''}</h2>
          ${chosen ? `<p class="dim">${esc(gameFilesLabel(chosen))}</p>` : ''}
          ${saves ? `<p>${esc(t('play.saves.last'))} · ${esc(last ? when(last.made_at) : t('play.saves.noBackups'))}</p>` : ''}
          ${savesHtml(saves, running, savesBusy)}
          <details id="install-tools"><summary id="show-install">${esc(t('play.details'))}</summary>
          <div class="stack">
          <dl class="kv">
            <dt>${esc(t('play.gameFiles'))}</dt>
            <dd>${chosen ? `${esc(gameFilesLabel(chosen))}<div class="path">${esc(chosen.path)}</div>` : `<span class="faint">${esc(t('common.notSet'))}</span>`}</dd>
            <dt>${esc(t('play.dlc'))}</dt>
            <dd>${report && report.dlc && report.dlc.length ? `${esc(t(report.dlc.length === 1 ? 'play.dlcFound' : 'play.dlcFoundMany', { count: report.dlc.length }))}<div class="path">${esc(report.dlc_dir)}</div>` : `<span class="faint">${esc(t('play.dlcNone'))}</span>`}</dd>
            <dt>${esc(t('play.setup'))}</dt>
            <dd>${setup && setup.complete ? esc(t('common.complete')) : `<span class="faint">${esc(left.length ? t('common.todo', { list: left.join(', ') }) : t('common.notStarted'))}</span>`}</dd>
            <dt>${esc(t('play.exe'))}</dt>
            <dd>${ov.exe_exists ? esc(t('common.built')) : `<span class="faint">${esc(t('common.notBuiltYet'))}</span>`}<div class="path">${esc(ov.exe)}</div></dd>
            <dt>${esc(t('play.runFolder'))}</dt>
            <dd><div class="path">${esc(ov.game_dir)}</div></dd>
          </dl>
          <div class="row wrap">
            <button class="btn" id="open-dir" data-help="${esc(t('play.runFolderContents'))}" ${ov.repo_ok ? '' : 'disabled'}>${icon('folder-open')}${esc(t('play.openRunFolder'))}</button>
            <button class="btn" id="open-mods" data-help="${esc(t('play.modsHint'))}" ${ov.repo_ok ? '' : 'disabled'}>${icon('package')}${esc(t('play.openModsFolder'))}</button>
            <button class="btn" id="build-pipelines" data-help="${esc(t('play.buildPipelinesHint'))}" ${ready && !running ? '' : 'disabled'}>${icon('gauge')}${esc(t('play.buildPipelines'))}</button>
            ${steam.available ? `<button class="btn" id="add-steam" title="${esc(t('play.addToSteamHint'))}" ${ov.exe_exists && !addingSteam ? '' : 'disabled'}>${icon(addingSteam ? 'loader-circle' : 'gamepad-2', addingSteam ? 'spin' : '')}${esc(t(steam.added ? 'play.updateSteam' : 'play.addToSteam'))}</button>` : ''}
          </div>
          <p class="faint">${esc(t('play.footer'))}</p>
          </div></details>
        </div>
      </div>`;
    for (const id of open) el.querySelector('#' + id)?.setAttribute('open', '');
    if (selectedBackup && saves?.backups.some(b => b.name === selectedBackup)) el.querySelector('#saves-pick').value = selectedBackup;
    refreshIcons();
    showLead();
    el.querySelectorAll('[data-restore]').forEach(b => b.addEventListener('click', async () => {
      changingMods = true;
      draw();
      try {
        await api('mods_switch_all', { target: failedMods.target, restore: b.dataset.restore === 'true' });
      } catch (e) {
        toast(errText(e), 'error');
      }
      failedMods = await api('mods_list').catch(() => null);
      setup = await api('setup_status').catch(() => setup);
      changingMods = false;
      draw();
    }));
    el.querySelector('#recover-folder')?.addEventListener('click', () => api('open_run_mods').catch((e) => toast(errText(e), 'error')));
    el.querySelector('#recover-mods')?.addEventListener('click', () => ctx.go('mods'));
    el.querySelector('#recover-setup')?.addEventListener('click', () => ctx.go('setup'));
    el.querySelector('#play')?.addEventListener('click', () => start('play'));
    el.querySelector('#to-setup')?.addEventListener('click', () => ctx.go('setup'));
    el.querySelector('#exp-chip')?.addEventListener('click', () => ctx.go('settings', { tab: 'experimental' }));
    el.querySelector('#open-dir')?.addEventListener('click', () => api('open_game_dir').catch((e) => toast(errText(e), 'error')));
    el.querySelector('#open-mods')?.addEventListener('click', () => api('open_mods_dir').catch((e) => toast(errText(e), 'error')));
    el.querySelector('#build-pipelines')?.addEventListener('click', () => start('build_pipelines', { force: false }));
    el.querySelector('#skip-build')?.addEventListener('click', () => api('skip_pipelines').catch((e) => toast(errText(e), 'error')));
    el.querySelector('#add-steam')?.addEventListener('click', async () => {
      addingSteam = true;
      draw();
      try {
        toast(await api('add_to_steam'), 'ok');
      } catch (e) {
        toast(errText(e), 'error');
      }
      steam = await api('steam_status').catch(() => steam);
      addingSteam = false;
      draw();
    });
    el.querySelector('#saves-backup')?.addEventListener('click', () =>
      savesAct(() => api('saves_backup_now'), (b) => t('play.saves.backedUp', { name: b.name })),
    );
    el.querySelector('#saves-open')?.addEventListener('click', () => api('saves_open_backups').catch((e) => toast(errText(e), 'error')));
    el.querySelector('#saves-restore')?.addEventListener('click', async () => {
      const target = { root: saves.root, backups_dir: saves.backups_dir, prepared: saves.prepared };
      const name = el.querySelector('#saves-pick')?.value;
      const b = saves.backups.find((x) => x.name === name);
      if (!b || !(await ctx.confirm(t('play.saves.restoreAsk', { when: when(b.made_at) }), t('play.saves.restore'), t('common.no')))) return;
      savesAct(() => api('saves_restore', { name, target }), (kept) => (kept ? t('play.saves.restoredKept', { name: kept.name }) : t('play.saves.restored')));
    });
    el.querySelector('#saves-import')?.addEventListener('click', async () => {
      const target = { root: saves.root, backups_dir: saves.backups_dir, prepared: saves.prepared };
      const path = await api('saves_pick_import').catch((e) => (toast(errText(e), 'error'), null));
      if (!path || !(await ctx.confirm(t('play.saves.importAsk', { path }), t('play.saves.import'), t('common.no')))) return;
      savesAct(() => api('saves_import', { path, target }), (kept) => (kept ? t('play.saves.importedKept', { name: kept.name }) : t('play.saves.imported')));
    });
    el.querySelector('#bug-report')?.addEventListener('click', () => makeBugReport());
    el.querySelectorAll('[data-open]').forEach((b) =>
      b.addEventListener('click', () => api('open_game_file', { name: b.dataset.open }).catch((e) => toast(errText(e), 'error'))),
    );
  }

  ctx.onSetup(async (progress) => {
    if (progress.state === 'running') return;
    [ov, setup, saves] = await Promise.all([
      api('get_overview').catch(() => ov),
      api('setup_status').catch(() => setup),
      api('saves_info').catch(() => saves),
    ]);
    draw();
  });

  ctx.onStatus(async (s) => {
    // a pipeline build that ended without starting the game: say how it went
    if (status.state === 'building' && s.state === 'idle' && s.message) toast(statusMsg(s), 'ok');
    const ended = (status.state === 'running' || status.state === 'building') && s.state !== 'running' && s.state !== 'building';
    status = s;
    if (s.crashed && s.mods_dir) failedMods = await api('mods_list').catch(() => null);
    if (ended) saves = await api('saves_info').catch(() => saves); // the backup made before this run
    draw();
  });
  ctx.help(t('play.intro'));
  draw();
}
