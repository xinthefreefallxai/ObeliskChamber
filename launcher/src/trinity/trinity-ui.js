/*
 * The launcher's Trinity page (ObeliskChamber's own, from XiØN's Trinity launcher surface, github.com/XiONDiGiTaL/Trinity, MIT:
 * see LICENSE in this folder). We own the page: its text goes through the launcher's translations and every part can be reached
 * with a controller. The data, catalog.json and prefixes.json, is Trinity's and is copied from it as is, so the
 * listings and capabilities read in English, as Trinity publishes them.
 */
import catalog from './catalog.json';
import prefixes from './prefixes.json';
import { classifyInterface, validateRegistry } from './prefix-core.mjs';
import { t } from '../i18n.js';

const ICONS = {
  spark: '<path d="M12 2.8l1.8 5.4L19.2 10l-5.4 1.8L12 17.2l-1.8-5.4L4.8 10l5.4-1.8L12 2.8Z"/><path d="M19 16.5l.8 2.2 2.2.8-2.2.8-.8 2.2-.8-2.2-2.2-.8 2.2-.8.8-2.2Z"/>',
  cube: '<path d="M12 2.8l8 4.6v9.2l-8 4.6-8-4.6V7.4l8-4.6Z"/><path d="M4.3 7.6L12 12l7.7-4.4M12 12v9"/>',
  layers: '<path d="M12 3l9 5-9 5-9-5 9-5Z"/><path d="M3 12l9 5 9-5M3 16l9 5 9-5"/>',
  terminal: '<rect x="3" y="4" width="18" height="16" rx="2"/><path d="M7 9l3 3-3 3M13 15h4"/>',
  search: '<circle cx="11" cy="11" r="7"/><path d="M20 20l-4-4"/>',
  arrow: '<path d="M5 12h14M14 7l5 5-5 5"/>',
  'arrow-down': '<path d="M12 5v14M7 14l5 5 5-5"/>',
  check: '<path d="M20 6L9 17l-5-5"/>',
  key: '<circle cx="8" cy="15" r="4"/><path d="M11 12l9-9M17 6l3 3M14 9l2 2"/>',
  compass: '<circle cx="12" cy="12" r="9"/><path d="M15.5 8.5l-2.3 4.7-4.7 2.3 2.3-4.7 4.7-2.3Z"/>'
};

const icon = (name) => `<svg class="trinity-icon" viewBox="0 0 24 24" aria-hidden="true" fill="none" stroke="currentColor" stroke-width="1.5" stroke-linecap="round" stroke-linejoin="round">${ICONS[name] ?? ICONS.cube}</svg>`;
const esc = (value) => String(value ?? '').replace(/[&<>"']/g, (char) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[char]));
const tx = (key, vars) => esc(t(`trinityPage.${key}`, vars));
const labelForHost = (id) => catalog.houses.find((house) => house.id === id)?.name ?? id;
const logoUrl = new URL('./trinity.png', import.meta.url).href;
const KINDS = ['runtime', 'launcher', 'standard', 'bridge'];

// The compatibility record is newer than the catalog. Keep catalog versions separate from host API versions.
// XiONDiGiTaL/Trinity d83519a, docs/COMPATIBILITY.md §2e, checked 2027-01-01.
const compatibility = {
  'obelisk-chamber': { release: '0.6.0', api: 7, key: 'obelisk', tone: 'warn' },
  emblemweave: { release: '0.1.48-beta.1', api: 7, key: 'emblem', tone: 'ok' },
  'fefw-recomp': { release: '0.7.0-beta.1', api: 6, key: 'fefw', tone: 'warn' },
};

// tabindex="0": a stop for the launcher's controller focus (menu.js), so a pad reaches and scrolls to each card and listing
function hostCard(house) {
  const host = compatibility[house.id];
  return `<article class="trinity-house" tabindex="0" id="trinity-house-${esc(house.id)}" data-tone="${esc(host?.tone ?? house.tone)}" style="--house-accent:${esc(house.accent)}">
    <div class="trinity-house-top">
      <span class="trinity-monogram">${esc(house.monogram)}</span>
      <span class="trinity-status"><i></i>${host ? tx(`${host.key}Status`) : esc(house.status)}</span>
    </div>
    <div class="trinity-house-name">${esc(house.name)}</div>
    <dl class="trinity-house-meta">
      <div><dt>${tx('prefix')}</dt><dd><code>${esc(house.prefix)}</code></dd></div>
      <div><dt>${tx('hostApi')}</dt><dd>${host ? `NxModApi ${host.api} · v${host.release}` : esc(house.host_api)}</dd></div>
      <div><dt>${tx('surface')}</dt><dd>${esc(house.launcher)}</dd></div>
    </dl>
    <p>${host ? tx(`${host.key}Evidence`) : esc(house.evidence)}</p>
  </article>`;
}

function listingRow(item) {
  const kind = KINDS.includes(item.kind) ? t(`trinityPage.kind.${item.kind}`) : item.kind;
  return `<article class="trinity-listing" tabindex="0" id="trinity-listing-${esc(item.id)}" data-kind="${esc(item.kind)}" data-hosts="${esc(item.hosts.join(' '))}" data-search="${esc(`${item.id} ${item.name} ${item.summary} ${item.kind} ${kind} ${item.hosts.map(id => `${labelForHost(id)} ${catalog.houses.find(h => h.id === id)?.prefix ?? ""}`).join(' ')}`.toLowerCase())}">
    <div class="trinity-listing-main">
      <div class="trinity-listing-id">${esc(item.id)}</div>
      <h3>${esc(item.name)}</h3>
      <p>${esc(item.summary)}</p>
    </div>
    <div class="trinity-listing-side">
      <span class="trinity-kind">${esc(kind)}</span>
      <span class="trinity-version">v${esc(item.version)}</span>
      <span class="trinity-listing-status" data-tone="${esc(item.tone)}">${esc(item.status)}</span>
      <div class="trinity-hosts">${item.hosts.map((id) => `<span title="${esc(labelForHost(id))}">${esc(catalog.houses.find((h) => h.id === id)?.monogram ?? id)}</span>`).join('')}</div>
    </div>
  </article>`;
}

function prefixRows() {
  return [
    ...prefixes.neutral.map((entry) => ({ ...entry, id: entry.owner, kind: t(entry.prefix === 'nxp.' ? 'trinityPage.prefixAbi' : 'trinityPage.prefixPortable') })),
    ...prefixes.hosts.map((entry) => ({ ...entry, owner: labelForHost(entry.id), kind: t('trinityPage.prefixHost') }))
  ].map((entry) => `<div class="trinity-prefix-row"${entry.accent ? ` style="--prefix-accent:${esc(entry.accent)}"` : ''}>
    <code>${esc(entry.prefix)}</code>
    <span>${esc(entry.owner)}</span>
    <span class="trinity-kind">${esc(entry.kind)}</span>
  </div>`).join('');
}

export function renderTrinity(view) {
  const current = catalog.houses.find((house) => house.id === 'obelisk-chamber');
  const validation = validateRegistry(prefixes);
  const total = catalog.listings.length;
  const listings = (n) => t(n === 1 ? 'trinityPage.listingOne' : 'trinityPage.listingMany', { count: n });

  view.innerHTML = `<div class="page trinity-page" data-trinity-host="obelisk-chamber"${current ? ` style="--t-host-accent:${esc(current.accent)}"` : ''}>
   <div class="page-scroll trinity-scroll">
    <section class="trinity-hero">
      <div class="trinity-logo-row">
        <img class="trinity-logo" src="${logoUrl}" alt="Trinity">
      </div>
      <div class="trinity-hero-copy">
        <div class="trinity-eyebrow"><i></i>${tx('eyebrow')}</div>
        <p class="trinity-intro">${tx('intro')}</p>
        <div class="trinity-badges">
          <span>${icon('cube')} ${tx('badgeLaunchers', { count: catalog.houses.length })}</span>
          <span>${icon('layers')} ${tx('badgeCatalog', { version: catalog.version })}</span>
          <span>${icon('key')} ${tx('badgePrefixes', { count: prefixes.hosts.length + prefixes.neutral.length })}</span>
          <span class="${validation.ok ? 'ok' : 'warn'}">${icon(validation.ok ? 'check' : 'compass')} ${tx(validation.ok ? 'registryValid' : 'registryAttention')}</span>
        </div>
        <button type="button" class="trinity-jump" id="trinity-jump">${icon('arrow-down')} ${tx('browse')}</button>
      </div>
    </section>

    <section class="trinity-section" id="trinity-registry">
      <div class="trinity-section-head">
        <div><span class="trinity-kicker">${tx('registryKicker')}</span><h2>${tx('registryTitle')}</h2></div>
        <span class="trinity-count" id="trinity-result-count">${esc(listings(total))}</span>
      </div>
      <div class="trinity-toolbar">
        <label class="trinity-search">${icon('search')}<input id="trinity-search" aria-label="${tx('searchPlaceholder')}" type="search" placeholder="${tx('searchPlaceholder')}" autocomplete="off" spellcheck="false"></label>
        <div class="trinity-filters row" role="group" aria-label="${tx('filterLabel')}">
          <button type="button" class="active" aria-pressed="true" data-filter="all">${tx('kind.all')}</button>
          ${KINDS.map((k) => `<button type="button" aria-pressed="false" data-filter="${k}">${tx(`kind.${k}`)}</button>`).join('')}
        </div>
      </div>
      <div class="trinity-list">${catalog.listings.map(listingRow).join('')}</div>
      <p class="trinity-empty" id="trinity-empty" hidden>${tx('empty')}</p>
    </section>

    <details><summary id="trinity-hosts">${tx('supported')}</summary>
    <section class="trinity-metrics" aria-label="${tx('glance')}">
      <div><strong>${catalog.houses.length}</strong><span>${tx('metricLaunchers')}</span><em>${tx('metricLaunchersSub')}</em></div>
      <div><strong>${total}</strong><span>${tx('metricListings')}</span><em>${tx('metricListingsSub')}</em></div>
      <div><strong>${prefixes.hosts.length + prefixes.neutral.length}</strong><span>${tx('metricPrefixes')}</span><em>${tx('metricPrefixesSub')}</em></div>
      <div><strong>${catalog.capabilities.length}</strong><span>${tx('metricCapabilities')}</span><em>${tx('metricCapabilitiesSub')}</em></div>
    </section>

    <section class="trinity-section">
      <div class="trinity-section-head">
        <div><span class="trinity-kicker">${tx('launchersKicker', { date: '2027-01-01' })}</span><h2>${tx('launchersTitle')}</h2></div>
        <span class="trinity-count">${tx('launchersCount', { count: catalog.houses.length })}</span>
      </div>
      <div class="trinity-houses">${[current, ...catalog.houses.filter(h => h !== current)].filter(Boolean).map(hostCard).join('')}</div>
    </section>

    </details>
    <details><summary id="trinity-developer">${tx('developer')}</summary>
    <section class="trinity-lower">
      <div class="trinity-panel trinity-prefix-panel">
        <div class="trinity-panel-head">
          <span class="trinity-panel-icon">${icon('key')}</span>
          <div><span class="trinity-kicker">${tx('prefixKicker')}</span><h2>${tx('prefixTitle')}</h2></div>
        </div>
        <p class="trinity-panel-copy">${tx('prefixCopy').replace(/(^|[\s(（])(trinity\.|nxp\.)/g, '$1<code>$2</code>')}</p>
        <div class="trinity-prefix-table" tabindex="0">${prefixRows()}</div>
        <div class="trinity-checker">
          <label for="trinity-prefix-check">${tx('checkLabel')}</label>
          <input id="trinity-prefix-check" type="text" value="emblemweave.ui.panel" autocomplete="off" spellcheck="false">
          <div id="trinity-prefix-result" class="trinity-check-result" aria-live="polite"></div>
        </div>
      </div>

      <div class="trinity-panel trinity-contract-panel">
        <div class="trinity-panel-head">
          <span class="trinity-panel-icon">${icon('terminal')}</span>
          <div><span class="trinity-kicker">${tx('contractKicker')}</span><h2>${tx('contractTitle')}</h2></div>
        </div>
        <ul class="trinity-rules">
          ${catalog.capabilities.map((capability) => `<li tabindex="0"><span>${icon('check')}</span><div><strong>${esc(capability.name)}</strong><p>${esc(capability.detail)}</p></div></li>`).join('')}
        </ul>
        <div class="trinity-note" tabindex="0">${tx('note')}</div>
      </div>
    </section>

    </details>
    <footer class="trinity-footer">
      <span><i class="${validation.ok ? 'ok' : 'warn'}"></i>${tx(validation.ok ? 'footerOk' : 'footerBad')}</span>
      <span>${tx('footerCatalog', { schema: catalog.schema, revision: catalog.revision })}</span>
      <span class="trinity-footer-link">github.com/XiONDiGiTaL/Trinity</span>
    </footer>
   </div>
  </div>`;

  const search = view.querySelector('#trinity-search');
  const list = view.querySelector('.trinity-list');
  const empty = view.querySelector('#trinity-empty');
  const count = view.querySelector('#trinity-result-count');
  let kind = 'all';

  const applyFilter = () => {
    const query = search.value.trim().toLowerCase();
    let shown = 0;
    for (const row of list.querySelectorAll('.trinity-listing')) {
      const kindMatch = kind === 'all' || row.dataset.kind === kind;
      const queryMatch = !query || row.dataset.search.includes(query);
      row.hidden = !(kindMatch && queryMatch);
      if (!row.hidden) shown += 1;
    }
    empty.hidden = shown !== 0;
    count.textContent = listings(shown);
  };

  view.querySelector('#trinity-jump')?.addEventListener('click', () => {
    view.querySelector('#trinity-registry')?.scrollIntoView({ behavior: 'smooth', block: 'start' });
    view.querySelector('#trinity-search')?.focus({ preventScroll: true });
  });

  // The launcher cards sit side by side on a wide window: make them one .row there, so Left / Right move between them and
  // Up / Down leave the row (menu.js). Stacked in one column on a narrow window, each card stays its own stop for Up / Down.
  const houses = view.querySelector('.trinity-houses');
  const wide = window.matchMedia('(min-width: 921px)');
  const lay = () => {
    if (!document.contains(houses)) return void wide.removeEventListener('change', lay);   // the page was left
    houses.classList.toggle('row', wide.matches);
  };
  houses.classList.toggle('row', wide.matches);
  wide.addEventListener('change', lay);

  search.addEventListener('input', applyFilter);
  view.querySelectorAll('[data-filter]').forEach((button) => {
    button.addEventListener('click', () => {
      kind = button.dataset.filter;
      view.querySelectorAll('[data-filter]').forEach(other => {
        other.classList.toggle('active', other === button);
        other.setAttribute('aria-pressed', String(other === button));
      });
      applyFilter();
    });
  });

  const checker = view.querySelector('#trinity-prefix-check');
  const checkerResult = view.querySelector('#trinity-prefix-result');
  const check = () => {
    const result = classifyInterface(checker.value, prefixes);
    const bad = result.kind === 'invalid' || result.kind === 'unknown';
    const owner = result.kind === 'host' ? labelForHost(result.owner) : result.owner;
    checkerResult.dataset.tone = bad ? 'warn' : 'ok';
    checkerResult.innerHTML = bad
      ? `<span>${icon('compass')}</span><div><strong>${tx('notAccepted')}</strong><p>${esc(result.reason)}.</p></div>`
      : `<span>${icon('check')}</span><div><strong>${esc(result.kind.toUpperCase())} / ${esc(owner)}</strong><p>${tx('localName')} <code>${esc(result.local)}</code>${result.alias ? `, ${tx('canonical')} <code>${esc(result.prefix)}</code>` : ''}.</p></div>`;
  };
  checker.addEventListener('input', check);
  check();

  return view.querySelector('.trinity-page');
}
