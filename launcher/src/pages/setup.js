import { nativeLinux } from '../target.js';
import { listen } from '@tauri-apps/api/event';
import { api, esc, icon, refreshIcons, toast, errText } from '../util.js';
import { t } from '../i18n.js';
import { checkText, dumpText, stepDetail, stepTitle, toolText, toolHint, warnText } from '../rusttext.js';

// one listener for the session; the page being shown sets the handler
let nupHandler = null;
listen('nup-progress', (ev) => nupHandler && nupHandler(ev.payload));
const nupPct = (p) => (p && p.total ? Math.min(100, Math.floor((100 * p.done) / p.total)) : 0);
const nupMsg = (p) =>
  p && p.total
    ? t(p.file ? 'setup.unpackingNupFile' : 'setup.unpackingNup', { pct: nupPct(p), file: p.file || '' })
    : t('setup.readingNup');

const MAX_LOG = 600;
// The first Set up needs about 30 GB free (README): warn below that while Set up is not finished (a part already built needs less).
const LOW_SPACE = 30e9;

/*
 * The step titles, the check labels and the dump messages come from the Rust side (setup.rs, dump.rs) in English and are
 * translated in rusttext.js; `checkText` keeps a label it does not know as it came.
 */
function checkLabel(label) {
  const text = checkText(label);
  return text === label ? (label === 'exefs/main is decrypted' || /^supported version \(/.test(label) ? text : null) : text;
}
const dumpError = (s) => dumpText(s);
const progressMsg = (m) => dumpText(m);

function candidateHtml(c, chosen) {
  const title = c.kind === 'base' ? t('common.baseGame') : c.kind === 'update' ? t('common.update', { version: c.version })
    : c.kind === 'patch' || c.patch ? t('setup.patchDump') : t('common.folder');
  const used = chosen && chosen.path === c.path;
  const unneeded = chosen && !used && !c.ok;
  const chip = used
    ? `<span class="chip ok">${icon('circle-check')}${esc(t('setup.willBeUsed'))}</span>`
    : c.ok ? `<span class="chip">${esc(t('setup.valid'))}</span>`
    : unneeded ? `<span class="chip">${esc(t('setup.notNeeded'))}</span>`
    : `<span class="chip danger">${icon('circle-x')}${esc(t('setup.notUsable'))}</span>`;
  return `
    <div class="candidate ${used ? 'chosen' : ''}">
      <div class="row between"><h3>${esc(title)}</h3>${chip}</div>
      <div class="path">${esc(c.path)}</div>
      ${c.base ? `<div class="path faint">${esc(t('setup.patchBase', { version: c.base.game_version, path: c.base.path }))}</div>` : ''}
      ${unneeded ? '' : `<ul class="checks">${c.checks.map((k) => `<li class="${k.ok ? 'ok' : 'bad'}">${icon(k.ok ? 'circle-check' : 'circle-x')}${esc(checkLabel(k.label) || k.label)}</li>`).join('')}</ul>`}
      ${!unneeded && c.checks.some((k) => k.label === 'exefs/main is decrypted' && !k.ok) ? `<p class="faint">${esc(t('setup.encryptedHint'))}</p>` : ''}
    </div>`;
}

function toolsHtml(tools) {
  const missing = tools.filter((tool) => !tool.ok);
  const tail = !missing.length
    ? t('setup.toolsAllFound')
    : missing.length === 1
      ? t('setup.toolsMissingOne')
      : t('setup.toolsMissingMany', { count: missing.length });
  return `
    <div class="card">
      <h2>${icon('list-checks')}${esc(t('setup.toolsTitle'))}</h2>
      <p class="dim">${esc(t('setup.toolsIntro') + tail)}</p>
      <div class="tools">
        ${tools.map((tool) => `<span class="${tool.ok ? 'ok' : 'bad'}">${icon(tool.ok ? 'circle-check' : 'circle-x')} ${esc(toolText(tool.name))}</span><span class="${tool.ok ? 'faint' : 'dim'}">${esc(tool.ok ? tool.found : toolHint(tool.hint))}</span>`).join('')}
      </div>
    </div>`;
}


function stepsHtml(s) {
  const left = [...new Set((s.mod_results || []).filter(r => r.status !== 'applied').map(r => r.mod))];
  const p = s.progress;
  const running = p.state === 'running';
  const pct = p.total ? Math.floor((100 * p.done) / p.total) : 0;
  const label = s.complete ? t('setup.checkAgain') : s.steps.some((x) => x.state === 'done') ? t('setup.continueSetup') : t('setup.setUp');
  const stepIcon = (x) => (x.state === 'done' ? 'circle-check' : x.state === 'running' ? 'loader-circle' : 'circle');
  return `
    <div class="card" id="steps-card">
      <h2>${icon('hammer')}${esc(t('setup.setUp'))}</h2>
      <div class="stack">
        <ul class="steps">${s.steps.map((x) => `<li class="${x.state}">${icon(stepIcon(x), x.state === 'running' ? 'spin' : '')}${esc(stepTitle(x))}${stepDetail(x) ? `<span class="step-detail">${esc(stepDetail(x))}</span>` : ''}</li>`).join('')}</ul>
        ${running ? `<p class="dim">${esc(progressMsg(p.message))}</p><progress max="100" ${p.total ? `value="${pct}"` : ''}></progress>
          <p class="faint">${esc((p.total ? t('setup.progressDone', { done: p.done, total: p.total }) : '') + t('setup.pauseHint'))}</p>` : ''}
        ${(p.warnings || []).map((w) => `<div class="banner warn">${icon('triangle-alert')}<div>${esc(warnText(w))}</div></div>`).join('')}
        ${p.state === 'error' ? `<div class="banner danger">${icon('circle-x')}<div style="white-space: pre-wrap">${esc(progressMsg(p.message))}</div></div>` : ''}
        ${p.state === 'done' && left.length ? `<div class="banner warn">${esc(t('mods.finishedLeft', { list: left.join(', ') }))}</div>` : p.state === 'cancelled' || p.state === 'done' ? `<p class="dim">${esc(progressMsg(p.message))}</p>` : ''}
        ${!running && !s.complete && p.state !== 'error' ? `<p class="faint">${esc(t('setup.firstRunHint', { jobs: s.jobs }))}</p>` : ''}
        <div class="row">
          ${running
            ? `<button class="btn" id="setup-cancel">${icon('circle-x')}${esc(t('setup.pause'))}</button>`
            : `<button class="btn ${s.complete ? '' : 'primary'}" id="setup-run" ${s.cpu_problem ? 'disabled' : ''}>${icon('hammer')}${esc(label)}</button>`}
          ${s.complete && !running ? `<button class="btn primary" id="to-play">${icon('play')}${esc(t('setup.goToPlay'))}</button>` : ''}
          ${s.complete && s.package && !running ? `<button class="btn quiet" id="setup-rebuild" data-help="${esc(t('setup.rebuildHint'))}">${icon('rotate-cw')}${esc(t('setup.rebuild'))}</button>` : ''}
          <button class="btn quiet" id="open-log">${icon('file-text')}${esc(t('setup.openFullLog'))}</button>
        </div>
      </div>
    </div>`;
}

export async function render(el, ctx) {
  const [cfg, ov] = await Promise.all([api('get_config'), api('get_overview')]);
  let path = cfg.dump_dir || '';
  // a patch dump's base game files (src-tauri/src/dump.rs) and the version picked when the folder holds more than one
  let base = cfg.base_dump_dir || '';
  let build = cfg.game_build || '';
  let saved = path;
  let savedChoice = base + '|' + build;
  const scanArgs = () => ({ path, base, build });
  let report = null;
  let status = null;
  let log = [];
  let nupBusy = false;
  ctx.guard(() => !nupBusy);
  let backup = '', importError = '';
  let nupProgress = null;
  const refresh = async () => {
    report = path && ov.repo_ok ? await api('validate_dump', scanArgs()) : null;
    status = ov.repo_ok ? await api('setup_status') : null;
    if (status) log = status.log.slice();
  };
  await refresh();

  function drawLog() {
    const box = el.querySelector('#log');
    if (!box) return;
    const atEnd = box.scrollTop + box.clientHeight >= box.scrollHeight - 8;
    box.textContent = log.join('\n');
    if (atEnd) box.scrollTop = box.scrollHeight;
  }

  function bindSteps() {
    el.querySelector('#setup-run')?.addEventListener('click', async () => {
      try {
        await api('start_setup');
        status = await api('setup_status');
        draw();
      } catch (e) {
        toast(errText(e), 'error');
      }
    });
    // Rebuild the game code: the next Set up lifts and links ObeliskChamber.exe again (src-tauri/src/setup.rs forget_build)
    el.querySelector('#setup-rebuild')?.addEventListener('click', async () => {
      if (!(await ctx.confirm(t('setup.rebuildAsk'), t('setup.rebuild'), t('common.no')))) return;
      try {
        await api('rebuild_game_code');
        await api('start_setup');
        status = await api('setup_status');
        draw();
      } catch (e) {
        toast(errText(e), 'error');
      }
    });
    el.querySelector('#setup-cancel')?.addEventListener('click', () => api('cancel_setup'));
    el.querySelector('#to-play')?.addEventListener('click', () => ctx.go('play'));
    el.querySelector('#open-log')?.addEventListener('click', () => api('open_setup_log').catch((e) => toast(errText(e), 'error')));
  }

  function draw(advance = false) {
    const opened = [...el.querySelectorAll('details[open]')].map(d => d.id);
    const ok = !importError && report?.chosen;
    if (!ov.repo_ok) {
      el.innerHTML = `<div class="page"><div class="hero"><h1>${esc(t('setup.title'))}</h1></div>
        <div class="banner danger">${icon('circle-x')}<div>${esc(t('setup.repoMissing'))}</div></div>
        <button class="btn primary" id="choose-repo">${esc(t('settings.repoDir.label'))}</button></div>`;
      el.querySelector('#choose-repo').onclick = () => ctx.go('settings', { tab: 'launcher' });
      refreshIcons();
      return;
    }
    const confirmed = ok && saved === path && savedChoice === base + '|' + build;
    const stage = !confirmed ? 0 : status.complete && status.progress.state !== 'running' ? 2 : 1;
    el.innerHTML = `
      <div class="page setup-page">
        <div class="journey">${['play.gameFiles', 'setup.setUp', 'nav.play'].map((key, i) =>
          `<span ${i === stage ? 'aria-current="step"' : ''}>${i + 1} · ${esc(t(key))}</span>`).join('<i></i>')}</div>
        <div class="hero">
          <h1>${esc(ctx.firstRun ? t('setup.titleFirstRun') : t('setup.title'))}</h1>
          ${confirmed ? '' : `<p class="dim">${esc(t('setup.chooseIntro'))}</p>`}
          ${nativeLinux ? `<div class="banner info">${icon('info')}<div>${esc(t('linux.mods'))}</div></div>` : ''}
        </div>
        ${ov.exe_gone && status && !status.complete ? `<div class="banner warn">${icon('triangle-alert')}<div>${esc(t('play.exeGone'))}</div></div>` : ''}
        ${ov.not_writable ? `<div class="banner danger">${icon('circle-x')}<div>${esc(t('common.notWritable', { path: ov.game_dir }))}</div></div>` : ''}
        ${status && !status.complete && ov.free_bytes != null && ov.free_bytes < LOW_SPACE ? `<div class="banner warn">${icon('triangle-alert')}<div>${esc(t('setup.lowSpace', { free: Math.floor(ov.free_bytes / 1e9), path: ov.game_dir }))}</div></div>` : ''}

        ${confirmed ? stepsHtml(status) : ''}
        <details id="source-files" ${confirmed ? '' : 'open'}><summary id="select-files">${esc(t('play.gameFiles'))}${ok ? ' · ' + esc(t('setup.valid')) : ''}</summary>
        <div class="card">
          <div class="stack">
            <div class="row wrap">
              <input type="text" aria-label="${esc(t('play.gameFiles'))}" id="path" spellcheck="false" placeholder="${esc(t('setup.pathPlaceholder'))}" value="${esc(path)}" />
              <button class="btn ${ok ? '' : 'primary'}" id="browse" ${nupBusy ? 'disabled' : ''}>${icon('folder-open')}${esc(t('common.browse'))}</button>
              <button class="btn" id="browse-nup" ${nupBusy ? 'disabled' : ''}>${icon('file-archive')}${esc(t('setup.nup'))}</button>
            </div>
            ${nupBusy ? `<p class="dim" id="nup-msg">${esc(nupMsg(nupProgress))}</p><progress max="100" value="${nupPct(nupProgress)}"></progress>` : ''}
            ${backup ? `<p class="dim">${esc(backup)}</p>` : ''}
            <details id="file-help"><summary id="show-file-help">${esc(t('settings.details'))}</summary>
              <p class="dim">${esc(t('setup.intro'))}</p><p class="dim">${esc(t('setup.nupHint'))}</p>
              <p class="dim">${esc(t('setup.dumpHint'))}</p></details>
            ${status.package ? `<p class="faint">${esc(t('setup.packageComplete'))}</p>` : ''}
          </div>
        </div>

        ${report && report.errors.length ? `<div class="banner danger">${icon('circle-x')}<div>${report.errors.map((e) => esc(dumpError(e))).join('<br>')}</div></div>` : ''}
        ${report && report.candidates.length ? `<details id="checks" ${ok ? '' : 'open'}><summary id="show-checks">${esc(t('setup.fileChecks'))}</summary>
          <div class="stack">${report.candidates.map((c) => candidateHtml(c, report.chosen)).join('')}</div></details>` : ''}
        ${report && report.versions && report.versions.length > 1 ? `<div class="card"><h2>${icon('layers')}${esc(t('setup.versionTitle'))}</h2>
          <div class="row"><select id="game-build">${report.versions.map(([id, v], i) => `<option value="${esc(id)}" ${report.chosen && report.chosen.build === id ? 'selected' : ''}>${esc(t(i === 0 ? 'setup.versionNewest' : 'setup.versionItem', { version: v }))}</option>`).join('')}</select></div>
          <p class="faint">${esc(t('setup.versionHint'))}</p></div>` : ''}
        ${importError ? `<div class="banner danger" id="import-error" role="alert" tabindex="-1">${esc(importError)}</div>` : ''}
        ${importError || report?.candidates.some((c) => c.patch) || base ? `<div class="card"><h2>${icon('folder')}${esc(t('setup.baseTitle'))}</h2>
          <div class="row"><input type="text" id="base" spellcheck="false" placeholder="${esc(t('setup.basePlaceholder'))}" value="${esc(base)}" />
          <button class="btn" id="browse-base">${icon('folder-open')}${esc(t('common.browse'))}</button></div>
          <p class="faint">${esc(t('setup.baseHint'))}</p></div>` : ''}
        ${report && report.dlc && report.dlc.length ? `<div class="banner info">${icon('package')}<div>${esc(t('setup.dlcFound', { list: report.dlc.join(', ') }))}</div></div>` : ''}

        <div class="row" ${ok && !confirmed ? '' : 'hidden'}>
          <button class="btn primary" id="use" ${ok && status.progress.state !== 'running' ? '' : 'disabled'}>${icon('circle-check')}${esc(t('setup.useFiles'))}</button>
        </div>

        </details>
        ${status.cpu_problem ? `<div class="banner danger" id="cpu-problem">${icon('circle-x')}<div><strong>${esc(t('setup.cpuProblem'))}</strong> ${esc(status.cpu_problem)}</div></div>` : ''}
        ${!status.cpu_problem && status.cpu_note ? `<div class="banner info" id="cpu-note">${icon('info')}<div><strong>${esc(t('setup.cpuCompat'))}</strong> ${esc(status.cpu_note)}</div></div>` : ''}

        ${status.package ? '' : `<details id="tools" ${status.tools.some(tool => !tool.ok) ? 'open' : ''}>
          <summary id="show-tools">${esc(t('setup.toolsTitle'))}</summary>${toolsHtml(status.tools)}</details>`}
        <details id="setup-log"><summary id="show-log">${esc(t('setup.log'))}</summary>
          <div class="logbox" id="log"></div>
        </details>
      </div>`;
    for (const id of opened) {
      if (id === 'source-files' && advance && confirmed) continue;
      el.querySelector('#' + id)?.setAttribute('open', '');
    }
    if (nupBusy) el.querySelectorAll('button, input, select').forEach((control) => { control.disabled = true; });
    refreshIcons();
    drawLog();
    const input = el.querySelector('#path');
    const check = async () => {
      importError = '';
      path = input.value.trim();
      report = path ? await api('validate_dump', scanArgs()).catch((e) => ({ errors: [errText(e)], candidates: [], chosen: null })) : null;
      draw(true);
    };
    input.addEventListener('change', check);
    el.querySelector('#game-build')?.addEventListener('change', (e) => {
      build = e.target.value;
      check();
    });
    const baseInput = el.querySelector('#base');
    baseInput?.addEventListener('change', () => {
      base = baseInput.value.trim();
      check();
    });
    el.querySelector('#browse-base')?.addEventListener('click', async () => {
      const picked = await api('pick_folder', { title: t('setup.baseTitle'), start: baseInput.value || null });
      if (picked) {
        base = picked;
        check();
      }
    });
    input.addEventListener('keydown', (e) => e.key === 'Enter' && check());
    el.querySelector('#browse').addEventListener('click', async () => {
      const picked = await api('pick_folder', { title: t('setup.chooseDumpTitle'), start: input.value || null });
      if (picked) {
        input.value = picked;
        check();
      }
    });
    el.querySelector('#browse-nup').addEventListener('click', async () => {
      const picked = await api('pick_nup', { start: null });
      if (!picked || !(await ctx.confirm(t('setup.unpackAsk'), t('setup.nup'), t('common.no')))) return;
      backup = importError = '';
      nupBusy = true;
      nupProgress = null;
      draw();
      try {
        const unpacked = await api('import_nup', { path: picked, current: path, base, build });
        if (unpacked.base) base = unpacked.base;
        path = unpacked.path;
        if (unpacked.backup) backup = t('setup.unpackBackup', { path: unpacked.backup, files: unpacked.extras.join(', ') || '—' });
        // Import can replace nup_dump in place, even when the saved path is unchanged.
        await refresh();
      } catch (e) {
        report = null;
        importError = errText(e);
      }
      nupBusy = false;
      draw(!importError);
      if (importError) el.querySelector('#import-error')?.focus();
    });
    el.querySelector('#use').addEventListener('click', async () => {
      try {
        await api('save_dump', scanArgs());
        saved = path;
        savedChoice = base + '|' + build;
        status = await api('setup_status');
        toast(t('setup.filesSaved'), 'ok');
        draw(true);
      } catch (e) {
        toast(errText(e), 'error');
      }
    });
    bindSteps();
    if (advance) {
      const next = confirmed ? (status.complete ? '#to-play' : '#setup-run:enabled, #setup-cancel') : '#use:enabled';
      el.querySelector(next)?.focus();
    }
  }

  nupHandler = (p) => {
    nupProgress = p;
    const msg = el.querySelector('#nup-msg');
    if (msg) {
      msg.textContent = nupMsg(p);
      const bar = msg.nextElementSibling;
      if (bar) bar.value = nupPct(p);
    }
  };
  ctx.onLog((lines) => {
    log.push(...lines);
    if (log.length > MAX_LOG) log = log.slice(log.length - MAX_LOG);
    drawLog();
  });
  ctx.onSetup(async (p) => {
    if (p.state === 'running' && status && status.progress.state === 'running' && status.progress.step === p.step) {
      status = { ...status, progress: p };
    } else {
      status = await api('setup_status');
    }
    const card = el.querySelector('#steps-card');
    if (card) {
      const stage = status.complete && p.state !== 'running' ? 2 : 1;
      el.querySelectorAll('.journey span').forEach((step, i) => {
        if (stage === i) step.setAttribute('aria-current', 'step');
        else step.removeAttribute('aria-current');
      });
      const follow = card.contains(document.activeElement);
      card.outerHTML = stepsHtml(status);
      refreshIcons();
      bindSteps();
      if (follow && status.complete) el.querySelector('#to-play')?.focus();
    } else {
      draw();
    }
  });
  draw();
}
