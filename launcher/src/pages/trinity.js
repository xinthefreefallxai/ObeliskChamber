/**
 * Trinity screen adapter for ObeliskChamber's Tauri launcher.
 *
 * ObeliskChamber treats non-title screens as framed panels. The shared surface
 * detects the host id and drops its radii and soft edges to match that frame.
 */
import { renderTrinity } from '../trinity/trinity-ui.js';
import { t } from '../i18n.js';

export async function render(view, ctx) {
  renderTrinity(view, { host: 'obelisk-chamber' });
  ctx?.help?.(t('nav.trinityHelp'));   // ObeliskChamber change: fill the help box, as the other pages do
}
