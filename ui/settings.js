// SPDX-License-Identifier: MIT
//
// Settings.
//
// Every control here applies the moment it is changed. There are no Save
// buttons: a setting that has been moved and not yet saved is a state where
// somebody leaves the page believing they did something, and the only way to
// never be in it is to not have it.

const SETTINGS_PAGES = [
  ['general', 'General'], ['experts', 'Experts'], ['providers', 'Providers'],
  ['generation', 'Generation'], ['hardware', 'Hardware'], ['runtimes', 'Runtimes'],
  ['training', 'Training'], ['tools', 'Tools'], ['server', 'Server'],
  ['about', 'About'],
];

// --- one setting -------------------------------------------------------------------

/// A control bound to one path in the configuration.
///
/// `kind` is how it is drawn and how its value is read back: bool, int,
/// float, string, text (several lines), secret, choice (with `extra` as the
/// list of [value, label] pairs) or slider (with `extra` as {min, max, step}).
/// A bool's `extra.change` names the action that saves it, for one that does
/// more than save.
function setting(path, label, kind, hint, extra) {
  const value = at(state.config, path);
  const id = 'f-' + path.replace(/\./g, '-');
  const note = hint ? `<div class="hint">${hint}</div>` : '';
  const bind = { id, 'data-path': path, 'data-change': (kind === 'bool' && extra && extra.change) || 'set' };

  if (kind === 'bool') {
    return `<div class="field"><label class="check"><input type="checkbox"${
      attrs({ ...bind, checked: !!value, disabled: extra && extra.disabled })}> ${label}</label>${note}</div>`;
  }
  if (kind === 'choice') {
    return `<div class="field"><label for="${id}">${label}</label><select${attrs(bind)}>${
      extra.map(([v, text]) => `<option value="${escape(v)}"${v === value ? ' selected' : ''}>${
        escape(text)}</option>`).join('')}</select>${note}</div>`;
  }
  if (kind === 'slider') {
    // A slider for getting close and a box for getting it exact, both the
    // same setting. Dragging redraws the number as it moves and saves when
    // the dragging stops.
    const numeric = Number.isInteger(extra.step) ? 'int' : 'float';
    const shared = { 'data-path': path, 'data-kind': numeric, min: extra.min, max: extra.max,
                     step: extra.step, value: value == null ? '' : value };
    return `<div class="field"><label for="${id}">${label}</label><div class="slider-row">
        <input type="range"${attrs({ ...shared, id, 'data-input': 'slide', 'data-follow': true })}>
        <input type="number"${attrs({ ...shared, 'data-change': 'set', 'aria-label': label })}>
      </div>${note}</div>`;
  }
  if (kind === 'text') {
    return `<div class="field"><label for="${id}">${label}</label><textarea rows="${
      (extra && extra.rows) || 5}"${attrs(bind)}>${escape(value || '')}</textarea>${note}</div>`;
  }
  const type = kind === 'int' || kind === 'float' ? 'number' : kind === 'secret' ? 'password' : 'text';
  return `<div class="field"><label for="${id}">${label}</label><input${
    attrs({ ...bind, type, 'data-kind': kind, value: value == null ? '' : value,
            step: kind === 'float' ? 'any' : null, autocomplete: 'off', spellcheck: 'false',
            placeholder: extra && extra.placeholder })}>${note}</div>`;
}

actions.set = (element) => configure(patchOf(element.dataset.path, valueOf(element)));

/// A slider being dragged: shown at once, saved a moment after it stops.
let slideTimer = null;
actions.slide = (element) => {
  const path = element.dataset.path;
  const value = valueOf(element);
  const keys = path.split('.');
  const leaf = keys.pop();
  const node = keys.reduce((n, key) => n[key], state.config);
  node[leaf] = value;
  render();
  clearTimeout(slideTimer);
  slideTimer = setTimeout(() => configure(patchOf(path, value)), 250);
};

/// A long install, as it goes: what it is doing, how far along, and -- when
/// it failed -- enough of the log to act on without opening the file.
function progressView(p, title, cancel, dismiss) {
  if (!p || p.phase === 'idle') return '';
  const failed = p.phase === 'failed';
  return `<div class="install">
      <div class="row"><strong>${escape(title)}</strong>
        <span class="${failed ? 'bad' : 'status'}">${escape(p.label || p.phase)}</span>
        ${p.running ? `<button class="action" data-act="${cancel}">Stop</button>`
                    : `<button class="action" data-act="${dismiss}">Dismiss</button>`}</div>
      ${p.running ? `<div class="bar"><span style="width:${Math.round((p.percent || 0) * 100)}%"></span></div>
        <div class="status">${escape(p.step || '')}</div>` : ''}
      ${failed ? `<div class="bad" style="margin-top:.6rem">${escape(p.error)}</div>` : ''}
      ${(failed || p.running) && p.log && p.log.length
        ? `<details class="work"${failed ? ' open' : ''}><summary>the log</summary>
             <pre class="install-log">${escape(p.log.join('\n'))}</pre>
             <div class="status">${escape(p.log_file)}</div></details>` : ''}
    </div>`;
}

// --- General -------------------------------------------------------------------------

function pageGeneral(c) {
  const models = state.models;
  const here = models ? models.models.length : null;
  return `<h1>General</h1>
    <h2>MODELS</h2>
    <div class="field"><label for="models-dir">Models folder</label>
      <div class="row">
        <input id="models-dir" data-change="models-dir" spellcheck="false"
               value="${escape(models ? models.directory : (c.models_dir || ''))}">
        <button class="action" data-act="models-browse">Browse</button>
      </div>
      <div class="hint">${here === null ? 'Looking...'
        : models.problem ? `<span class="bad">${escape(models.problem)}</span>`
        : count(here, 'model')}</div>
      <div class="row" style="margin-top:.6rem">
        <button class="action" data-act="models-rescan">Rescan</button>
        <button class="action" data-act="models-reset">Reset to default</button></div></div>

    <h2 style="margin-top:1.8rem">DELEGATOR</h2>
    <div class="field"><label for="router-model">Delegator model</label>
      ${delegatorPicker(c)}
      <div class="hint">Picks the expert.</div></div>
    ${setting('routing.keep_delegator_loaded', 'Always keep loaded', 'bool', 'Uses more memory.')}
    ${setting('routing.min_confidence', 'Confidence floor', 'slider',
      'Below this, the default expert answers.', { min: 0, max: 1, step: 0.01 })}

    <h2 style="margin-top:1.8rem">APPEARANCE</h2>
    <div class="field"><label for="ui-font">Font</label>
      <input id="ui-font" list="ui-fonts" data-change="ui-font" spellcheck="false" autocomplete="off"
             placeholder="System" value="${escape((c.ui && c.ui.font) || '')}">
      <datalist id="ui-fonts">${(state.fonts || [])
        .map((family) => `<option value="${escape(family)}"></option>`).join('')}</datalist>
      <div class="hint">Empty for the system font.</div></div>`;
}

actions['ui-font'] = (e) => configure({ ui: { font: e.value.trim() } });

actions['router-model'] = (e) => configure({ router: { model: splitModel(e.value).model } });

/// Delegators to fetch, the best first, with what each file costs. Measured
/// with crucible-routebench in 1.0.0 on an RTX 4070, Qwen3 4B Instruct 2507
/// at four bits, Apache-2.0 and the starter's 4B file, routed 54 of the 54
/// benchmark questions, 50 of the 50 in tools/routes and 29 of the 31 steps
/// in tools/routes/steps.json (what a handoff is routed on), in 120 to 200
/// ms a route. LFM2.5 1.2B got 49, 48 and 27 in 90 to 120 ms, LFM2.5 2.6B
/// 51, 49 and 27, and gpt-oss-20b, five times the file, 52, 50 and 30. (The
/// answer-or-build decision they were measured on too went with Build mode.)
/// A machine is offered the best whose file is at most a quarter
/// of its cards' memory (on a Mac, its GPU's share), so the experts keep the
/// rest; with no card, the smallest. `known` reads a chosen file as that
/// model in any quantization, or as one no better.
const DELEGATORS = [
  { name: 'Qwen3 4B', query: 'Qwen3-4B-Instruct-2507', repo: 'unsloth/Qwen3-4B-Instruct-2507-GGUF',
    file: 'Qwen3-4B-Instruct-2507-Q4_K_M.gguf', bytes: 2497281120, known: /qwen3-4b-instruct-2507/i },
  { name: 'LFM2.5 1.2B', query: 'LFM2.5-1.2B-Instruct', repo: 'LiquidAI/LFM2.5-1.2B-Instruct-GGUF',
    file: 'LFM2.5-1.2B-Instruct-Q8_0.gguf', bytes: 1246255456, known: /lfm2\.5-(1\.2|2\.6)b/i },
];
/// The one Get fetched, and the delegator chosen when it was asked for.
let delegatorWanted = null;
const delegatorChosen = () => (state.config && state.config.router && state.config.router.model) || '';

/// The best delegator this machine's cards hold beside the experts.
function delegatorFits() {
  const cards = ((state.devices && state.devices.gpus) || []).reduce((sum, g) => sum + (g.memory_total || 0), 0);
  return DELEGATORS.find((d) => d.bytes * 4 <= cards) || DELEGATORS[DELEGATORS.length - 1];
}

/// That one, when the delegator chosen is lower on the list. A model the
/// list does not know is not judged.
function delegatorBetter(chosen) {
  const file = (chosen || '').split(/[\\/]/).pop();
  const at = file ? DELEGATORS.findIndex((d) => d.known.test(file)) : -1;
  const best = delegatorFits();
  return at > DELEGATORS.indexOf(best) ? best : null;
}

/// The menu, with a way to fetch a delegator. That is one for a folder with
/// nothing in it that can route here (a GGUF, or an MLX model where MLX
/// runs), or a better one than the one chosen when the cards hold it. Either
/// is seated at once when the folder holds it, and otherwise opens Models on
/// it, to be seated once it is in the folder unless another was chosen
/// meanwhile.
function delegatorPicker(c) {
  const chosen = c.router ? c.router.model : '';
  const select = modelSelect(chosen, '', { id: 'router-model', 'data-change': 'router-model' }, true);
  const none = state.models && !state.models.problem
    && !state.models.models.some((m) => isGguf(m) || (m.format === 'mlx' && !cannotRun(m)));
  if (none) return `<div class="row">${select}<button class="action" data-act="delegator-get">Get one</button></div>`;
  const better = delegatorBetter(chosen);
  return better ? `<div class="row">${select}<span class="status">${escape(better.name)} routes better</span>
      <button class="action" data-act="delegator-get">Get it</button></div>` : select;
}
/// The model in the folder that is `wanted`: its own file, else any file
/// `known` reads as it (another quantization, or another person's upload).
/// Never an MLX copy or the original, whose names can match too, since the
/// list's are GGUF.
function delegatorInFolder(wanted) {
  const files = (state.models ? state.models.models : []).filter(isGguf);
  return files.find((m) => fileName(m.name) === wanted.file)
      || files.find((m) => wanted.known.test(fileName(m.name))) || null;
}
actions['delegator-get'] = () => {
  const wanted = delegatorFits();
  // One the folder holds already is seated as it is, not fetched again.
  const here = delegatorInFolder(wanted);
  if (here) return configure({ router: { model: here.name } });
  delegatorWanted = { wanted, over: delegatorChosen() };
  marketShow(wanted.query, wanted.repo, wanted.file);
};
function seatWantedDelegator() {
  if (!delegatorWanted || !state.models || !state.config) return;
  if (delegatorChosen() !== delegatorWanted.over) {
    delegatorWanted = null;
    return;
  }
  const got = delegatorInFolder(delegatorWanted.wanted);
  if (!got) return;
  delegatorWanted = null;
  configure({ router: { model: got.name } });
}
afterDraw.push(seatWantedDelegator);
async function setModelsDir(path) {
  await configure({ models_dir: path });
  need('models', 'models', true);
}
actions['models-dir'] = (e) => setModelsDir(e.value.trim());
actions['models-browse'] = async () => {
  const path = await pickPath({ folder: true, title: 'Choose the models directory',
                                start: state.models ? state.models.directory : '' });
  if (path) await setModelsDir(path);
};
actions['models-rescan'] = () => need('models', 'models', true);
actions['models-reset'] = () => setModelsDir('');

// --- Experts --------------------------------------------------------------------------

/// What an expert's model runs on, where more than one runtime here can: the
/// one its format's models run on, or one of its own.
function runtimeSelect(expert, seat) {
  const file = seat.provider ? null : inFolder(seat.model);
  if (!file) return '';
  const able = (state.models.runtimes || []).filter((r) => r.formats.includes(file.format || 'gguf')
    && !(file.refused || []).includes(r.id));
  const own = seat.runtime || '';
  if (able.length < 2 && !own) return '';
  const standing = (state.config.runtimes || {})[file.format || 'gguf'];
  const usual = able.find((r) => r.id === standing) || able[0];
  const known = able.some((r) => r.id === own);
  return `<div class="row expert-runtime"><label for="runtime-${escape(expert.id)}">Runtime</label>
      <select id="runtime-${escape(expert.id)}" data-change="expert-runtime" data-id="${escape(expert.id)}">
        <option value=""${own ? '' : ' selected'}>Default${usual ? ` (${escape(usual.name)})` : ''}</option>
        ${able.map((r) => `<option value="${escape(r.id)}"${r.id === own ? ' selected' : ''}>${escape(r.name)}</option>`).join('')}
        ${own && !known ? `<option value="${escape(own)}" selected>${escape(runnerName(own))} (not here)</option>` : ''}
      </select></div>`;
}
actions['expert-runtime'] = (e) => guard(async () => {
  await call('expert.runtime', { id: e.dataset.id, runtime: e.value });
  await reloadConfig();
});

function pageExperts(c) {
  const roster = state.snapshot.experts || [];
  const rows = roster.map((e) => {
    const seat = (c.experts || []).find((x) => x.id === e.id) || {};
    return `<div class="card">
        <div class="title"><strong>${escape(e.name)}</strong><span class="tag">[${escape(e.tag)}]</span>
          ${e.default ? '<span class="tag ok">default</span>' : ''}
          ${e.phase === 'missing' ? '<span class="tag bad">missing</span>' : ''}
          ${e.provider ? `<span class="tag">${ICONS.cloud} ${escape(e.provider)}</span>` : ''}
          <button class="link right" data-act="expert-edit" data-id="${escape(e.id)}"
                  title="Its name, description, keywords and examples">Edit</button>
          <button class="link" data-act="expert-remove" data-id="${escape(e.id)}"
                  data-name="${escape(e.name)}"
                  title="Remove from the roster">Eject</button></div>
        <div class="hint" style="margin:.2rem 0 .6rem">${escape(e.blurb)}</div>
        ${modelSelect(seat.model || '', seat.provider || '',
            { 'data-change': 'expert-model', 'data-id': e.id, 'aria-label': `Model for ${e.name}` })}
        ${runtimeSelect(e, seat)}
      </div>`;
  }).join('') || '<p class="lede">No experts yet.</p>';

  const folder = state.models ? state.models.display : (c.models_dir || '');
  return `<h1>Experts</h1>
    <div class="row" style="margin-bottom:.6rem">
      <button class="action" data-act="new-expert">New expert</button>
      <button class="action" data-act="models-rescan">Rescan models</button>
      <button class="link" data-act="view" data-view="create">Fine-tune one</button></div>
    <p class="lede" style="margin-bottom:1.2rem"><code>${escape(folder)}</code>
      <button class="link" data-act="models-browse">Change</button></p>
    ${rows}
    <h2 style="margin-top:1.8rem">DEFAULT EXPERT</h2>
    <div class="field">
      <select data-change="default-expert" aria-label="Default expert">
        <option value=""${!at(c, 'routing.default_expert') ? ' selected' : ''}>(none)</option>
        ${roster.map((e) => `<option value="${escape(e.id)}"${
          at(c, 'routing.default_expert') === e.id ? ' selected' : ''}>${escape(e.name)}</option>`).join('')}
      </select>
      <div class="hint">Answers when routing is unsure.</div></div>`;
}

const reloadConfig = async () => { state.config = await call('config'); };
actions['expert-model'] = (e) => guard(async () => {
  await call('expert.set', { id: e.dataset.id, ...splitModel(e.value) });
  await reloadConfig();
});
actions['expert-remove'] = async (e) => {
  const sure = await confirmIt({ title: `Eject ${e.dataset.name}?`,
    body: 'The model file stays.',
    yes: 'Eject', no: 'Keep' });
  if (sure) await guard(async () => { await call('expert.remove', { id: e.dataset.id }); await reloadConfig(); });
};
actions['default-expert'] = (e) => configure({ routing: { default_expert: e.value } });

/// Everything about an expert but its model, which has its own box: what it
/// is called, what it is for, and what the delegator routes on.
actions['expert-edit'] = (e) => {
  const seat = (state.config.experts || []).find((x) => x.id === e.dataset.id);
  if (!seat) return;
  openModal({ kind: 'edit-expert', id: seat.id, name: seat.name || '', tag: seat.tag || '',
              description: seat.blurb || '', keywords: (seat.keywords || []).join(', '),
              examples: (seat.examples || []).join('\n') });
};
modals['edit-expert'] = (m) => `<div class="modal">
    <div class="head"><strong>Edit ${escape(m.name || 'expert')}</strong></div>
    <div class="body-pad">
      <div class="field"><label for="ee-name">Name</label>
        <input id="ee-name" data-input="ee-field" data-field="name" data-draft data-focus value="${escape(m.name)}"></div>
      <div class="field"><label for="ee-tag">Tag</label>
        <input id="ee-tag" data-input="ee-field" data-field="tag" data-draft maxlength="4" value="${escape(m.tag)}"></div>
      <div class="field"><label for="ee-what">Description</label>
        <textarea id="ee-what" rows="4" data-input="ee-field" data-field="description" data-draft>${
          escape(m.description)}</textarea>
        <div class="hint">Used for routing.</div></div>
      <div class="field"><label for="ee-keys">Keywords</label>
        <input id="ee-keys" data-input="ee-field" data-field="keywords" data-draft value="${escape(m.keywords)}">
        <div class="hint">Comma separated. Used without a delegator.</div></div>
      <div class="field"><label for="ee-examples">Examples</label>
        <textarea id="ee-examples" rows="3" data-input="ee-field" data-field="examples" data-draft>${
          escape(m.examples)}</textarea>
        <div class="hint">Questions it should take, one per line.</div></div>
      ${m.error ? `<div class="bad">${escape(m.error)}</div>` : ''}
    </div>
    <div class="feet">
      <button class="action" data-act="ee-save">Save</button>
      <button class="action" data-act="modal-close">Cancel</button>
    </div></div>`;
actions['ee-field'] = (e) => { state.modal[e.dataset.field] = e.value; };
actions['ee-save'] = async () => {
  const m = state.modal;
  try {
    await call('expert.edit', { id: m.id, name: m.name, tag: m.tag, description: m.description,
                                keywords: m.keywords, examples: m.examples });
  } catch (error) {
    m.error = error.message;
    render();
    return;
  }
  await reloadConfig();
  closeModal();
};

// --- Providers ---------------------------------------------------------------------------

/// Where a provider's key comes from, in words. Never the key.
function keyLine(key) {
  if (key.source === 'typed') return 'key saved';
  if (key.source === 'variable' || key.source === 'convention') {
    return `$${escape(key.variable)}${key.present === false ? ' (not set)' : ''}`;
  }
  return 'no key';
}

function pageProviders() {
  const data = state.providers;
  if (!data) return '<h1>Providers</h1><p class="lede">Reading...</p>';
  const cards = data.providers.map((p) => `<div class="card">
      <div class="title"><strong>${escape(p.name)}</strong>
        <span class="tag">${p.kind === 'anthropic' ? 'Anthropic API' : 'OpenAI-compatible'}</span>
        ${p.on_your_network ? '<span class="tag">on your network</span>' : ''}
        <button class="link right" data-act="provider-edit" data-id="${escape(p.id)}">Edit</button>
        <button class="link" data-act="provider-remove" data-id="${escape(p.id)}"
                data-name="${escape(p.name)}">Remove</button></div>
      <div class="hint">${escape(p.endpoint)}</div>
      <div class="hint ${p.key.source === 'none' && p.kind === 'anthropic' ? 'bad' : ''}">${keyLine(p.key)}</div>
      <div class="hint">${apart(p.models.length ? escape(p.models.join(', ')) : 'no model',
        p.seats.length ? escape(p.seats.join(', ')) : '')}</div>
    </div>`).join('');

  return `<h1>Providers</h1>
    <div class="row" style="margin-bottom:1.2rem">
      <button class="action" data-act="provider-new">Add a provider</button></div>
    ${cards}`;
}

/// The address a template stands for, written out. Anthropic's is the one the
/// API defaults to, which the list leaves empty.
const templateAddress = (k) => k.base_url || (k.kind === 'anthropic' ? 'https://api.anthropic.com' : '');

/// Add a provider, or change one: where it is, the key, and the model.
///
/// Nothing else is asked. Which of the two API shapes it speaks is worked out
/// from the address -- Anthropic's is Anthropic's, everything else speaks the
/// OpenAI one -- and what it is called comes from the template, or the
/// address when there was none. A template only fills in the address; it can
/// be ignored, and "Custom" is for anything not on the list.
modals.provider = (m) => {
  const known = state.providers ? state.providers.known : [];
  const preset = known.find((k) => k.name === m.preset);
  const listed = m.listed || [];
  return `<div class="modal">
    <div class="head"><strong>${m.id ? 'Edit ' + escape(m.name) : 'Add a provider'}</strong></div>
    <div class="body-pad">
      ${m.id ? '' : `<div class="field"><label for="pv-template">Template</label>
        <select id="pv-template" data-change="pv-template">
          <option value=""${m.preset ? '' : ' selected'}>Custom</option>
          ${known.map((k) => `<option value="${escape(k.name)}"${m.preset === k.name ? ' selected' : ''}>${
            escape(k.name)}</option>`).join('')}
        </select>
        ${preset && preset.note ? `<div class="hint">${escape(preset.note)}</div>` : ''}</div>`}
      <div class="field"><label for="pv-url">Address</label>
        <input id="pv-url" data-input="pv-field" data-field="base_url" data-draft spellcheck="false"
               value="${escape(m.base_url)}" placeholder="https://api.example.com/v1"
               ${m.id ? '' : 'data-focus'}></div>
      <div class="field"><label for="pv-key">API key</label>
        <input id="pv-key" type="password" data-input="pv-field" data-field="api_key" data-draft
               autocomplete="off" value="${escape(m.api_key)}"
               placeholder="${m.has_key ? 'saved' : preset && preset.key_variable
                 ? `key, env:NAME, or empty for $${escape(preset.key_variable)}` : 'key or env:NAME'}">
        <div class="hint">Stored in config.json.</div></div>
      <div class="field"><label for="pv-model">Model</label>
        <div class="row">
          <input id="pv-model" data-input="pv-field" data-field="model" data-draft spellcheck="false"
                 value="${escape(m.model)}">
          <button class="action" type="button" data-act="pv-list">${m.listing ? 'Asking...' : 'List'}</button>
        </div>
        ${listed.length ? `<select data-change="pv-pick" style="margin-top:.5rem" aria-label="Its models">
            <option value="">${count(listed.length, 'model')}</option>
            ${listed.map((name) => `<option value="${escape(name)}"${name === m.model ? ' selected' : ''}>${
              escape(name)}</option>`).join('')}</select>` : ''}
        ${m.note ? `<div class="hint">${escape(m.note)}</div>` : ''}</div>
      ${m.error ? `<div class="bad">${escape(m.error)}</div>` : ''}
    </div>
    <div class="feet">
      <button class="action" data-act="pv-save">${m.id ? 'Save' : 'Add provider'}</button>
      <button class="action" data-act="modal-close">Cancel</button>
    </div></div>`;
};

actions['provider-new'] = () => openModal({ kind: 'provider', id: '', name: '', preset: '',
  base_url: '', api_key: '', model: '', listed: [], has_key: false });
actions['provider-edit'] = (e) => {
  const p = state.providers.providers.find((x) => x.id === e.dataset.id);
  if (!p) return;
  openModal({ kind: 'provider', id: p.id, name: p.name, preset: '', base_url: p.endpoint,
              api_key: p.key.source === 'variable' ? 'env:' + p.key.variable : '',
              model: p.models[0] || '', listed: p.models, has_key: p.key.source === 'typed' });
};
actions['pv-template'] = (e) => {
  const m = state.modal;
  const k = (state.providers.known || []).find((x) => x.name === e.value);
  m.preset = k ? k.name : '';
  m.base_url = k ? templateAddress(k) : '';
  m.listed = [];
  m.note = '';
  // The fields are drafts, which a redraw leaves alone; this is the one time
  // the page means to overwrite what is in one.
  const field = document.getElementById('pv-url');
  if (field) field.value = m.base_url;
  render();
};
actions['pv-field'] = (e) => { state.modal[e.dataset.field] = e.value; };
actions['pv-pick'] = (e) => {
  if (!e.value) return;
  state.modal.model = e.value;
  const field = document.getElementById('pv-model');
  if (field) field.value = e.value;
};

/// What the form holds, as the request that saves or tests it.
///
/// The key is only sent when one was typed: an empty box means "the one on
/// file". The models are the one chosen, then any other this provider already
/// answers a seat with -- changing the model here must not take one away from
/// a seat that is using it.
function providerRequest(m) {
  const address = m.base_url.trim();
  const host = (address.match(/^[a-z]+:\/\/([^/:?#]+)/i) || [, ''])[1];
  const request = { base_url: address };
  if (m.id) {
    request.id = m.id;
  } else {
    request.name = m.preset || host || 'Provider';
  }
  if (m.api_key) request.api_key = m.api_key;
  const inUse = ((state.config && state.config.experts) || [])
    .filter((x) => m.id && x.provider === m.id).map((x) => x.model);
  request.models = [...new Set([m.model.trim(), ...inUse].filter(Boolean))];
  return request;
}
actions['pv-list'] = () => guard(async () => {
  const m = state.modal;
  m.listing = true; m.note = ''; render();
  try {
    const found = await call('provider.models', providerRequest(m));
    m.listed = found.models;
    m.note = '';
  } finally { m.listing = false; }
});
actions['pv-save'] = () => guard(async () => {
  const m = state.modal;
  if (!m.base_url.trim()) throw new Error('It needs an address.');
  const reply = await call('provider.save', providerRequest(m));
  closeModal();
  if (reply.warning) state.error = reply.warning;
  state.providers = await call('providers');
  await reloadConfig();
  // What its models take may be different with another key or address.
  forgetProfiles();
});
actions['provider-remove'] = async (e) => {
  const sure = await confirmIt({ title: `Remove ${e.dataset.name}?`,
    body: 'Its key is forgotten.', yes: 'Remove', no: 'Keep' });
  if (sure) await guard(async () => {
    await call('provider.remove', { id: e.dataset.id });
    state.providers = await call('providers');
    await reloadConfig();
    forgetProfiles();
  });
};

// --- Generation -----------------------------------------------------------------------------

function pageGeneration() {
  return `<h1>Generation</h1>
    <h2>SAMPLING</h2>
    ${setting('defaults.temperature', 'Temperature', 'slider', 'Higher is more random.',
      { min: 0, max: 2, step: 0.01 })}
    ${setting('defaults.top_p', 'Top P', 'slider', '', { min: 0, max: 1, step: 0.01 })}
    ${setting('defaults.top_k', 'Top K', 'slider', '0 is no limit.', { min: 0, max: 200, step: 1 })}
    ${setting('defaults.min_p', 'Min P', 'slider', '', { min: 0, max: 1, step: 0.01 })}
    ${setting('defaults.repeat_penalty', 'Repeat penalty', 'slider', '1 is off.', { min: 1, max: 2, step: 0.01 })}
    ${setting('defaults.repeat_last_n', 'Repeat window', 'int', 'Tokens.')}
    ${setting('defaults.max_tokens', 'Longest reply', 'int', 'Tokens. -1 is no limit.')}

    <h2 style="margin-top:1.8rem">PROMPTING</h2>
    ${setting('system_prompt', 'System prompt', 'text', '')}

    <h2 style="margin-top:1.8rem">CONTEXT</h2>
    ${setting('tools.overflow', 'When it is full', 'choice', '',
      [['rolling', 'Drop the oldest'], ['middle', 'Drop the middle'], ['stop', 'Stop']])}

    <h2 style="margin-top:1.8rem">LOADING</h2>
    ${setting('defaults.n_ctx', 'Context', 'int', 'Tokens.')}
    ${setting('defaults.n_gpu_layers', 'GPU layers', 'int', '-1 is all, 0 is none.')}
    ${setting('defaults.split_mode', 'Split', 'choice', '',
      [['layer', 'By layer'], ['row', 'By row'], ['none', 'No split']])}
    ${setting('defaults.n_batch', 'Batch', 'int', '')}
    ${setting('defaults.n_threads', 'Threads', 'int', '0 is every core.')}
    ${setting('defaults.flash_attn', 'Flash attention', 'bool', '')}`;
}

// --- Hardware ---------------------------------------------------------------------------------

const GPU_MODES = [
  ['auto', 'Automatic', 'llama.cpp decides.'],
  ['even', 'Even', 'By free memory.'],
  ['priority', 'Priority', 'Fill in order.'],
  ['single', 'One card', ''],
];

/// The order the cards are filled in, with any the config does not mention
/// appended: a card added since the order was set is still a card.
function gpuOrder() {
  const gpus = state.devices ? state.devices.gpus : [];
  const order = (at(state.config, 'gpu.priority') || []).filter((i) => i < gpus.length);
  for (let i = 0; i < gpus.length; i += 1) if (!order.includes(i)) order.push(i);
  return order;
}

function pageHardware(c) {
  const d = state.devices;
  if (!d) return '<h1>Hardware</h1><p class="lede">Looking...</p>';
  if (!d.gpus.length) {
    return `<h1>Hardware</h1><p class="lede">No GPUs found.</p>
      <button class="action" data-act="settings-page" data-page="runtimes">Runtimes</button>`;
  }
  const mode = at(c, 'gpu.mode') || 'auto';
  const order = gpuOrder();
  const unsplit = d.support.split;
  const cards = (mode === 'priority' ? order : d.gpus.map((_, i) => i)).map((index, place) => {
    const g = d.gpus[index];
    return `<div class="order-row">
        ${mode === 'priority' ? `<span class="order-n">${place + 1}</span>` : ''}
        <span class="order-name">${escape(g.name)} <span class="status">${apart(escape(g.backend),
          `${bytes(g.memory_free)} free of ${bytes(g.memory_total)}`)}</span></span>
        ${mode === 'priority' ? `
          <button class="action" data-act="gpu-move" data-at="${place}" data-by="-1" ${
            place === 0 ? 'disabled' : ''} aria-label="Move up">&uarr;</button>
          <button class="action" data-act="gpu-move" data-at="${place}" data-by="1" ${
            place === order.length - 1 ? 'disabled' : ''} aria-label="Move down">&darr;</button>` : ''}
      </div>`;
  }).join('');

  return `<h1>Hardware</h1>
    <h2>SPLIT ACROSS CARDS</h2>
    ${unsplit ? `<p class="lede bad" style="margin-bottom:.8rem">${escape(unsplit)}</p>` : ''}
    <div class="radios">${GPU_MODES.map(([value, label, gloss]) => `
      <label class="radio${mode === value ? ' on' : ''}">
        <input type="radio" name="gpu-mode" value="${value}" data-change="set" data-path="gpu.mode"${
          mode === value ? ' checked' : ''}${unsplit && value !== 'auto' && value !== 'single' ? ' disabled' : ''}>
        <span><strong>${label}</strong>${gloss ? `<span class="hint">${gloss}</span>` : ''}</span></label>`).join('')}</div>

    <h2 style="margin-top:1.6rem">${mode === 'priority' ? 'ORDER' : 'CARDS'}</h2>
    <div class="order">${cards}</div>
    ${mode === 'single' ? `<div class="field" style="margin-top:1rem">
      <label for="main-gpu">The card</label>
      <select id="main-gpu" data-change="set" data-path="gpu.main_gpu" data-kind="int">${
        d.gpus.map((g, i) => `<option value="${i}"${at(c, 'gpu.main_gpu') === i ? ' selected' : ''}>${
          escape(g.name)}</option>`).join('')}</select></div>` : ''}

    <h2 style="margin-top:1.6rem">MEMORY</h2>
    ${setting('gpu.gpu_only', 'Keep every layer on the GPU', 'bool',
      d.support.gpu_only ? `<span class="bad">${escape(d.support.gpu_only)}</span>` : 'Refuse a partial load.',
      { disabled: !!d.support.gpu_only })}
    ${setting('gpu.vram_only', 'Use dedicated VRAM only', 'bool',
      d.support.vram_only ? `<span class="bad">${escape(d.support.vram_only)}</span>` : 'No spilling into system RAM.',
      { disabled: !!d.support.vram_only })}`;
}

actions['gpu-move'] = (e) => {
  const order = gpuOrder();
  const from = Number(e.dataset.at);
  const to = from + Number(e.dataset.by);
  if (to < 0 || to >= order.length) return;
  [order[from], order[to]] = [order[to], order[from]];
  configure({ gpu: { priority: order } });
};

// --- Runtimes ------------------------------------------------------------------------------------

/// A fetch's step in a few words, with how far a download is as a ring: the
/// server says "downloading 4.2 MB of 17.1 MB", "unpacking" and the like.
const SIZE_UNITS = { B: 1, KB: 1024, MB: 1024 ** 2, GB: 1024 ** 3, TB: 1024 ** 4 };
function fetchStep(said) {
  const of = /^downloading ([\d.]+) (B|KB|MB|GB|TB) of ([\d.]+) (B|KB|MB|GB|TB)/.exec(said || '');
  if (of) {
    const fraction = (of[1] * SIZE_UNITS[of[2]]) / (of[3] * SIZE_UNITS[of[4]]);
    return `${ring(fraction)}<span class="status">Downloading</span>`;
  }
  const word = /^(downloading|unpacking)/.exec(said || '');
  return `${ring(-1)}<span class="status">${word ? (word[1] === 'unpacking' ? 'Unpacking' : 'Downloading')
                                                  : 'Installing'}</span>`;
}

/// Which llama.cpp Crucible runs on: the versions here and published, as LM
/// Studio lists its runtimes. One runs at a time; another is chosen for the
/// next start, and Restart starts on it now.
function llamaView() {
  const l = state.llama;
  if (!l) return '';
  const fetching = l.fetching;
  const newest = l.newer;
  const shown = l.versions.filter((v) => v.running || v.chosen || v.installed || v.disk > 0 || v.tag === newest);
  const rows = shown.map((v) => {
    const tags = [];
    if (v.running) tags.push('<span class="tag ok">running</span>');
    if (v.chosen && !v.running) tags.push('<span class="tag">next start</span>');
    if (v.lacking && v.lacking.length) tags.push(`<span class="tag bad">no ${escape(v.lacking.join(', '))}</span>`);
    if (v.stopped) tags.push(`<span class="tag bad" title="${escape(v.stopped)}">crashed</span>`);
    const size = v.installed || v.disk ? (v.disk ? bytes(v.disk) : '') : v.bytes ? bytes(v.bytes) : '';
    let buttons = '';
    if (fetching === v.tag) {
      buttons = `<span class="llama-step">${fetchStep(l.said)}</span>`;
    } else {
      if (!v.installed && v.published) {
        buttons += `<button class="action" data-act="llama-install" data-tag="${escape(v.tag)}"${
          fetching ? ' disabled' : ''}>Install</button>`;
      }
      if (v.installed && !v.chosen) {
        buttons += `<button class="action" data-act="llama-use" data-tag="${escape(v.tag)}">Use</button>`;
      }
      if (v.chosen && !v.running) {
        buttons += `<button class="action" data-act="llama-use" data-tag="${escape(v.tag)}">Restart</button>`;
      }
      if (!v.running && !v.bundled && !v.chosen && v.disk > 0) {
        buttons += `<button class="action" data-act="llama-delete" data-tag="${escape(v.tag)}">Delete</button>`;
      }
    }
    return `<div class="order-row llama-row">
        <span class="order-name"><strong>${escape(v.tag)}</strong> ${tags.join(' ')}
          ${size ? `<span class="status">${escape(size)}</span>` : ''}</span>
        ${buttons}</div>`;
  }).join('');
  return `<h2>LLAMA.CPP</h2>
    ${l.passed_over ? `<p class="lede bad">${escape(l.passed_over)}</p>` : ''}
    <div class="order">${rows}</div>
    ${l.error ? `<div class="hint bad">${escape(l.error)}</div>` : ''}`;
}

/// What a runtime is called, by its id.
function runnerName(id) {
  const all = state.runners ? state.runners.runners : (state.models && state.models.runtimes) || [];
  const one = all.find((r) => r.id === id);
  return one ? one.name : id;
}

/// One of the runtimes there are besides llama.cpp and MLX: what it is, what
/// it runs, and what can be done with it now.
function runnerRow(r) {
  const busy = r.working || r.waiting;
  const tags = r.runs.map((format) => `<span class="tag ok">runs ${escape(formatName(format))}</span>`).join(' ');
  const facts = apart(r.installed ? escape(r.installed) : '', escape(r.formats.map(formatName).join(', ')),
                      r.installed ? bytes(r.bytes) : r.download ? `${bytes(r.download)} to download` : '');
  let buttons = '';
  if (r.removing) {
    buttons = `<span class="llama-step">${ring(-1)}<span class="status">Deleting</span></span>`;
  } else if (busy) {
    buttons = `<span class="llama-step">${ring(r.part)}<span class="status">${escape(r.waiting ? 'Waiting' : r.said || 'Starting')}</span></span>
      <button class="action" data-act="runner-stop" data-id="${escape(r.id)}">Stop</button>`;
  } else {
    if (!r.installed) {
      buttons += `<button class="action" data-act="runner-install" data-id="${escape(r.id)}">Install</button>`;
    } else if (r.update) {
      buttons += `<button class="action" data-act="runner-install" data-id="${escape(r.id)}">Update to ${escape(r.latest)}</button>`;
    }
    if (r.installed) {
      buttons += `<button class="action" data-act="runner-delete" data-id="${escape(r.id)}" data-name="${escape(r.name)}">Delete</button>`;
    }
  }
  return `<div class="order-row llama-row">
      <span class="order-name"><strong title="${escape(`${r.page}\n${r.terms}`)}">${escape(r.name)}</strong> ${tags}
        <span class="status">${facts}</span>
        <span class="hint runner-about">${escape(r.about)}</span>
        ${r.installed && r.needs ? `<span class="hint bad runner-about">${escape(r.needs)}</span>` : ''}
        ${r.error ? `<span class="hint bad runner-about">${escape(r.error)}</span>` : ''}</span>
      ${buttons}</div>`;
}

/// The other runtimes, each with a version, a download and a Delete of its
/// own, and by name the ones that do not run here, under what they need.
function runnersView() {
  if (!state.runners) return '';
  const others = state.runners.runners.filter((r) => !r.built_in);
  const here = others.filter((r) => !r.needs || r.installed);
  const missing = new Map();
  for (const r of others) {
    if (r.needs && !r.installed) missing.set(r.needs, [...(missing.get(r.needs) || []), r.name]);
  }
  return `<h2 style="margin-top:1.6rem">MORE RUNTIMES</h2>
    <div class="order">${here.map(runnerRow).join('')}</div>
    ${missing.size ? `<div class="hint runner-missing">${
      [...missing].map(([needs, names]) => `${escape(needs)}: ${escape(names.join(', '))}`).join('<br>')}</div>` : ''}`;
}

/// Which runtime runs the models of a format, for each that more than one
/// here can run. An expert may have one of its own (see runtimeSelect).
function defaultsView() {
  if (!state.runners) return '';
  const rows = state.runners.formats.map((f) => {
    const able = state.runners.runners.filter((r) => r.formats.includes(f.id) && r.installed && !r.needs && !r.removing);
    if (able.length < 2) return '';
    const chosen = able.find((r) => r.id === f.runtime) || able[0];
    return `<div class="field runner-default"><label for="runs-${escape(f.id)}">${escape(f.name)}</label>
        <select id="runs-${escape(f.id)}" data-change="runner-use" data-format="${escape(f.id)}">${able.map((r, i) =>
          `<option value="${i ? escape(r.id) : ''}"${r === chosen ? ' selected' : ''}>${escape(r.name)}</option>`).join('')}</select></div>`;
  }).join('');
  return rows ? `<h2 style="margin-top:1.6rem">MODELS RUN ON</h2>${rows}` : '';
}

/// Read again, with everything that depends on what is installed.
async function reloadRunners() {
  state.runners = await call('runners.list');
  await reloadConfig();
  need('models', 'models', true);
  followRunners();
}
actions['runner-install'] = (e) => guard(async () => {
  await call('runners.install', { id: e.dataset.id });
  state.runners = await call('runners.list');
  followRunners();
});
actions['runner-stop'] = (e) => guard(async () => {
  await call('runners.cancel', { id: e.dataset.id });
  state.runners = await call('runners.list');
});
actions['runner-delete'] = async (e) => {
  const sure = await confirmIt({ title: `Delete ${e.dataset.name}?`,
    body: 'Its files are deleted. Your models stay.', yes: 'Delete', no: 'Keep' });
  if (sure) await guard(async () => {
    await call('runners.remove', { id: e.dataset.id });
    await reloadRunners();
  });
};
actions['runner-use'] = (e) => guard(async () => {
  try { await call('runners.use', { format: e.dataset.format, id: e.value }); }
  finally { await reloadRunners(); }
});

/// What the newest of each is, and how much there is to download, asked when
/// that was last heard more than a day ago and Auto-update may ask.
async function lookForRunners() {
  const day = Date.now() / 1000 - 24 * 3600;
  const old = state.runners.runners.some((r) => !r.built_in && !r.needs && (r.checked_at || 0) < day);
  if (!old || state.runners.checking || !at(state.config, 'ui.runtime_updates')) return;
  state.runners = await call('runners.check');
  render();
}

/// Asked again while one is being fetched or deleted, which nothing else
/// wakes the page for.
let followingRunners = false;
function followRunners() {
  const busy = (all) => !!all && all.runners.some((r) => r.working || r.waiting || r.removing);
  if (followingRunners || !busy(state.runners)) return;
  followingRunners = true;
  setTimeout(async () => {
    try {
      state.runners = await call('runners.list');
      if (!busy(state.runners)) await reloadRunners();
    } catch (e) { /* asked again below */ }
    followingRunners = false;
    render();
    followRunners();
  }, 700);
}

/// Keeping them all current: once a day on its own, or now.
function updatesView() {
  const l = state.llama;
  const m = state.mlx;
  const checking = (l && l.checking) || (m && m.checking) || (state.runners && state.runners.checking);
  const problem = (l && l.check_error) || (m && m.present && m.check_error);
  return `<div class="row llama-foot">
      ${setting('ui.runtime_updates', 'Auto-update', 'bool', '')}
      <button class="action" data-act="llama-check"${checking ? ' disabled' : ''}>${
        checking ? 'Checking' : 'Check'}</button>
      <span class="status">${problem ? `<span class="bad">${escape(problem)}</span>`
        : l && l.checked_at ? `Checked ${escape(ago(l.checked_at))}` : ''}</span>
    </div>`;
}

/// MLX's packages, where MLX runs: what is installed and an update to them.
function mlxView() {
  const m = state.mlx;
  if (!m || (!m.present && !m.here)) return '';
  if (!m.present) {
    return `<h2 style="margin-top:1.6rem">MLX</h2>
      <div class="order"><div class="order-row llama-row">
        <span class="order-name"><span class="status">Not installed</span></span>
        <button class="action" data-act="trainer-install" data-flavor="mlx">Install</button></div></div>`;
  }
  const newer = (m.newest_mlx_lm && m.newest_mlx_lm !== m.mlx_lm) || (m.newest_mlx && m.newest_mlx !== m.mlx);
  const action = m.updating ? `<span class="llama-step">${ring(-1)}<span class="status">Updating</span></span>`
    : newer ? `<button class="action" data-act="mlx-update" title="${
        escape(`mlx-lm ${m.newest_mlx_lm}, mlx ${m.newest_mlx}`)}">Update to ${escape(m.newest_mlx_lm || m.newest_mlx)}</button>`
    : '';
  return `<h2 style="margin-top:1.6rem">MLX</h2>
    <div class="order"><div class="order-row llama-row">
      <span class="order-name"><strong>mlx-lm ${escape(m.mlx_lm || '?')}</strong>
        <span class="status">mlx ${escape(m.mlx)}</span></span>
      ${action}</div></div>
    ${m.error ? `<div class="hint bad">${escape(m.error)}</div>` : ''}`;
}

/// Asked again while a version is being fetched or MLX updated, which
/// nothing else wakes the page for, and the backends reread when it is in.
let followingLlama = false;
function followLlama() {
  const fetching = state.llama && state.llama.fetching;
  const updating = state.mlx && state.mlx.updating;
  if (followingLlama || (!fetching && !updating)) return;
  followingLlama = true;
  setTimeout(async () => {
    try {
      if (fetching) {
        state.llama = await call('llama.versions');
        if (!state.llama.fetching) refreshRuntimes();
      }
      if (updating) state.mlx = await call('mlx.versions');
    } catch (e) { /* asked again below */ }
    followingLlama = false;
    render();
    followLlama();
  }, 700);
}

/// All at once, each answering for itself: MLX's takes pip a few seconds.
actions['llama-check'] = async () => {
  if (state.llama) state.llama = { ...state.llama, checking: true };
  if (state.mlx) state.mlx = { ...state.mlx, checking: true };
  if (state.runners) state.runners = { ...state.runners, checking: true };
  render();
  const mlxHere = state.mlx && state.mlx.present;
  const [llama, mlx, runners] = await Promise.allSettled([
    call('llama.check'), mlxHere ? call('mlx.check') : Promise.resolve(null), call('runners.check')]);
  if (runners.status === 'fulfilled') state.runners = runners.value;
  else if (state.runners) state.runners = { ...state.runners, checking: false };
  if (llama.status === 'fulfilled') state.llama = llama.value;
  else if (state.llama) state.llama = { ...state.llama, checking: false, check_error: llama.reason.message };
  if (mlx.status === 'fulfilled' && mlx.value) state.mlx = mlx.value;
  else if (state.mlx) state.mlx = { ...state.mlx, checking: false,
    check_error: mlx.status === 'rejected' ? mlx.reason.message : '' };
  render();
  followLlama();
};
actions['mlx-update'] = () => guard(async () => {
  await call('mlx.update');
  state.mlx = await call('mlx.versions');
  followLlama();
});
actions['llama-install'] = (e) => guard(async () => {
  await call('llama.install', { tag: e.dataset.tag });
  state.llama = await call('llama.versions');
  followLlama();
});
actions['llama-use'] = async (e) => {
  const tag = e.dataset.tag;
  const running = state.llama && state.llama.running === tag;
  if (!running) {
    const sure = await confirmIt({ title: `Restart on llama.cpp ${tag}?`,
      body: 'Crucible closes and opens again.', yes: 'Restart', no: 'Cancel' });
    if (!sure) return;
  }
  await guard(async () => {
    const said = await call('llama.use', { tag });
    if (!said.restarting) state.llama = await call('llama.versions');
  });
};
actions['llama-delete'] = async (e) => {
  const sure = await confirmIt({ title: `Delete llama.cpp ${e.dataset.tag}?`,
    body: 'Its files are deleted.', yes: 'Delete', no: 'Keep' });
  if (sure) await guard(async () => {
    await call('llama.remove', { tag: e.dataset.tag });
    state.llama = await call('llama.versions');
  });
};

function pageRuntimes() {
  const data = state.runtimes;
  if (!data) return '<h1>Runtimes</h1><p class="lede">Looking...</p>';
  if (!data.loadable) {
    return `<h1>Runtimes</h1><p class="lede">llama.cpp is built into this build.</p>${runnersView()}${defaultsView()}`;
  }
  const building = state.build && state.build.running;
  const cards = data.runtimes.map((r) => {
    const facts = [];
    if (r.installed) {
      facts.push(r.active ? count(r.devices, 'device') : 'no devices');
      facts.push(bytes(r.bytes));
      if (r.source) facts.push(r.source);
      if (r.built_at) facts.push(`built ${r.built_at}`);
    } else {
      facts.push('not installed');
      if (r.needs_tool) facts.push(`needs ${r.needs_tool}`);
    }
    const open = state.open.runtime === r.id;
    return `<div class="card">
        <div class="title"><strong>${escape(r.name)}</strong>
          <span class="tag ${r.active ? 'ok' : ''}">${r.active ? 'active' : r.installed ? 'idle' : ''}</span>
          ${r.stale ? '<span class="tag bad">built for another llama.cpp</span>' : ''}
          <button class="link right" data-act="runtime-open" data-id="${r.id}">${open ? 'Less' : 'More'}</button></div>
        <div class="hint">${escape(r.blurb)}</div>
        <div class="hint">${apart(...facts.map(escape))}</div>
        ${r.missing ? `<div class="hint bad">Missing ${escape(r.missing)}. Reinstall.</div>` : ''}
        ${!r.installed && !r.buildable && r.blocker ? `<div class="hint">${escape(r.blocker)}</div>` : ''}
        ${open ? `<div class="runtime-detail">
            <div><span>llama.cpp it was built for</span>${escape(r.llama_tag || 'unknown')}</div>
            <div><span>llama.cpp this build needs</span>${escape(r.needs_tag)}</div>
            <div><span>${count(r.modules.length, 'module')}</span>${
              r.modules.map((m) => escape(m.name) + (m.preferred && r.modules.length > 1 ? ' (in use)' : '')).join(', ')
                || 'none'}</div></div>` : ''}
        <div class="row" style="margin-top:.7rem">
          <button class="action" data-act="runtime-build" data-id="${r.id}" ${building ? 'disabled' : ''}>${
            r.installed ? 'Reinstall' : 'Install'}</button>
          ${r.installed ? `<button class="action" data-act="runtime-remove" data-id="${r.id}"
              data-name="${escape(r.name)}" ${building ? 'disabled' : ''}>Remove</button>` : ''}</div>
      </div>`;
  }).join('');
  return `<h1>Runtimes</h1>
    ${updatesView()}
    ${llamaView()}
    ${mlxView()}
    ${runnersView()}
    ${defaultsView()}
    <h2 style="margin-top:1.6rem">LLAMA.CPP BACKENDS</h2>
    ${progressView(state.build, 'Installing ' + ((state.build && state.build.backend) || ''),
                   'runtime-cancel', 'runtime-dismiss')}
    ${cards}
    <p class="lede" style="margin-top:1.2rem">${apart(escape(data.directory), bytes(data.bytes))}</p>`;
}

const refreshRuntimes = () => { need('runtimes', 'runtimes', true); need('devices', 'devices', true); };
actions['runtime-open'] = (e) => {
  state.open.runtime = state.open.runtime === e.dataset.id ? null : e.dataset.id; render();
};
actions['runtime-build'] = (e) => guard(async () => {
  await call('runtime.build', { backend: e.dataset.id });
  state.build = await call('runtime.progress');
});
actions['runtime-cancel'] = () => guard(() => call('runtime.cancel'));
actions['runtime-dismiss'] = () => guard(async () => { await call('runtime.dismiss'); state.build = null; });
actions['runtime-remove'] = async (e) => {
  const sure = await confirmIt({ title: `Remove ${e.dataset.name}?`,
    body: 'Its files are deleted.', yes: 'Remove', no: 'Keep' });
  if (sure) await guard(async () => { await call('runtime.remove', { backend: e.dataset.id }); refreshRuntimes(); });
};

// --- Training ---------------------------------------------------------------------------------------

function pageTraining() {
  const t = state.trainer;
  const flavors = state.flavors || [];
  if (!t) return '<h1>Training</h1><p class="lede">Looking...</p>';
  const installing = state.install && state.install.running;
  const facts = !t.present ? '' : `<div class="runtime-detail" style="border:0;padding:0">
      <div><span>Built for</span>${escape(t.flavor)}</div>
      <div><span>Python</span>${escape(t.python || 'unknown')}</div>
      <div><span>PyTorch</span>${escape(t.torch || 'not importable')}</div>
      <div><span>Size</span>${bytes(t.bytes)}</div>
      ${t.installed_at ? `<div><span>Installed</span>${escape(t.installed_at)}</div>` : ''}
      ${t.usable_gpus.length ? `<div><span>Cards it can train on</span>${escape(t.usable_gpus.join(', '))}</div>` : ''}
      ${t.unusable_gpus.length ? `<div><span class="bad">Cards it cannot</span>${
        escape(t.unusable_gpus.join(', '))}</div>` : ''}
    </div>`;
  return `<h1>Training</h1>
    ${progressView(state.install, 'Installing the trainer', 'trainer-cancel', 'trainer-dismiss')}
    <div class="card">
      <div class="title"><strong>${t.ready ? 'Ready' : t.present ? 'Installed, but not working' : 'Not installed'}</strong>
        ${t.present ? `<span class="tag ${t.ready ? 'ok' : 'bad'}">${escape(t.note || '')}</span>` : ''}</div>
      ${facts}
      <div class="row" style="margin-top:.8rem; flex-wrap:wrap">
        ${flavors.map((f) => `<button class="action${f.suggested ? ' toggle' : ''}" data-act="trainer-install"
            data-flavor="${f.id}" aria-pressed="${f.suggested}" ${installing ? 'disabled' : ''}
            title="${escape(f.note)}\nAbout ${bytes(f.download)} to download, ${bytes(f.installed)} on disk.">${
            t.present && t.flavor === f.id ? (t.ready ? 'Reinstall' : 'Repair') : 'Install'} ${f.id}</button>`).join('')}
        ${t.present ? `<button class="action" data-act="trainer-remove" ${installing ? 'disabled' : ''}>Remove</button>` : ''}
      </div>
      <div class="hint" style="margin-top:.6rem">Highlighted: recommended.</div>
    </div>
    <details class="work"><summary>What goes in it</summary>
      ${flavors.map((f) => `<div class="act">${apart(`<strong>${escape(f.id)}</strong>`,
        `${bytes(f.download)} to download, ${bytes(f.installed)} on disk`)}<br>${
        f.steps.map(escape).join(', ')}</div>`).join('')}
      <div class="act">All in ${escape(t.directory)}. cuda includes NVIDIA's proprietary libraries.</div>
    </details>
    <p class="lede" style="margin-top:1.2rem"><code>crucible --install-trainer</code></p>`;
}

actions['trainer-install'] = (e) => guard(async () => {
  await call('trainer.install', { flavor: e.dataset.flavor });
  state.install = await call('trainer.progress');
});
actions['trainer-cancel'] = () => guard(() => call('trainer.cancel'));
actions['trainer-dismiss'] = () => guard(async () => { await call('trainer.dismiss'); state.install = null; });
actions['trainer-remove'] = async () => {
  const sure = await confirmIt({ title: 'Remove the training environment?',
    body: 'Downloaded base models go too. Your experts stay.',
    yes: 'Remove', no: 'Keep' });
  if (sure) await guard(async () => { await call('trainer.remove'); need('trainer', 'trainer', true); });
};

// --- Tools --------------------------------------------------------------------------------------------

function pageTools(c) {
  const project = state.snapshot.project || {};
  const searching = !!at(c, 'tools.web_search');
  const provider = at(c, 'tools.search_provider');
  const processes = state.processes || [];
  return `<h1>Tools</h1>
    <h2>PROJECT</h2>
    <p class="lede">${project.open ? escape(project.root) : 'None open.'}</p>
    ${setting('tools.actions', 'Actions per prompt', 'slider', '', { min: 10, max: 200, step: 10 })}
    ${setting('tools.workshop_timeout', 'Command timeout (seconds)', 'slider', '',
      { min: 5, max: 900, step: 5 })}
    ${processes.length ? `<div class="field"><label>Running now</label>${processes.map((p) => `<div class="order-row">
        <span class="order-name"><code>${escape(p.name)}</code> ${escape(p.command)}
          <span class="status">${p.running ? `${span(p.seconds)}` : `exited ${p.status}`}</span></span>
        <button class="action" data-act="process-stop" data-name="${escape(p.name)}">Stop</button></div>`).join('')}</div>` : ''}

    <h2 style="margin-top:1.8rem">THE WEB</h2>
    ${setting('tools.web_search', 'Web search and pages', 'bool', 'Searches leave this machine.')}
    ${searching ? `
      ${setting('tools.search_provider', 'Search with', 'choice', provider === 'duckduckgo' ? 'No key needed.' : '',
        [['duckduckgo', 'DuckDuckGo'], ['wikipedia', 'Wikipedia'], ['searxng', 'searxng'], ['brave', 'Brave']])}
      ${setting('tools.search_endpoint', 'Endpoint', 'string', provider === 'searxng' ? '' : 'searxng only.',
        { placeholder: 'http://localhost:8888' })}
      ${provider === 'brave' ? setting('tools.search_api_key', 'API key', 'secret', 'Stored in config.json.') : ''}
      ${setting('tools.search_results', 'Results', 'slider', '', { min: 1, max: 20, step: 1 })}
      ${setting('tools.search_timeout', 'Search timeout (seconds)', 'slider', '', { min: 2, max: 60, step: 1 })}
      ${setting('tools.search_rounds', 'Searches per prompt', 'slider', '', { min: 1, max: 10, step: 1 })}` : ''}

    <h2 style="margin-top:1.8rem">THIS COMPUTER</h2>
    ${setting('tools.computer_control', 'Let experts use this computer', 'bool',
      'Screenshots, mouse and keyboard, as you.')}
    ${kitView()}
    ${mcpView(c)}`;
}

/// Programs that offer tools to every expert, over the Model Context
/// Protocol: what is added, whether each is running, and a form to add one.
function mcpView(c) {
  const servers = at(c, 'tools.mcp') || [];
  const status = (state.mcp && state.mcp.servers) || [];
  const row = (server, i) => {
    const s = status.find((x) => x.name === server.name) || {};
    const said = s.error ? `<span class="bad">${escape(s.error)}</span>`
               : s.running ? apart('running', count(s.tools, 'tool')) : server.enabled ? 'starts when wanted' : 'off';
    return `<div class="order-row">
        <span class="order-name"><strong>${escape(server.name)}</strong>
          <code>${escape([server.command].concat(server.args || []).join(' '))}</code>
          <span class="status">${said}</span></span>
        <label class="row" style="gap:.3rem"><input type="checkbox" data-change="mcp-toggle" data-index="${i}"
          ${server.enabled ? 'checked' : ''}> on</label>
        <button class="action" data-act="mcp-remove" data-index="${i}">Remove</button></div>`;
  };
  return `<h2 style="margin-top:1.8rem">MCP SERVERS</h2>
    <div class="hint" style="margin-bottom:.8rem">Programs that give every expert tools. Each runs as you.</div>
    ${servers.length ? `<div class="field">${servers.map(row).join('')}</div>` : ''}
    <form class="row" data-submit="mcp-add" style="gap:.4rem;flex-wrap:wrap;max-width:46rem">
      <input id="mcp-name" data-draft placeholder="name: github" aria-label="Server name" style="flex:0 0 9rem"
             autocomplete="off" spellcheck="false">
      <input id="mcp-command" data-draft placeholder="command: npx -y @modelcontextprotocol/server-github"
             aria-label="Command" style="flex:1 1 26rem" autocomplete="off" spellcheck="false">
      <input id="mcp-env" data-draft placeholder="optional: GITHUB_TOKEN=..." aria-label="Environment"
             style="flex:1 1 14rem" autocomplete="off" spellcheck="false">
      <button class="action">Add</button></form>`;
}

/// A command line in words, quotes keeping spaces: what the form is given.
function splitCommand(line) {
  const out = [];
  let word = '', quote = '';
  for (const ch of line.trim()) {
    if (quote) { if (ch === quote) quote = ''; else word += ch; }
    else if (ch === '"' || ch === "'") quote = ch;
    else if (/\s/.test(ch)) { if (word) { out.push(word); word = ''; } }
    else word += ch;
  }
  if (word) out.push(word);
  return out;
}

function mcpServers() { return JSON.parse(JSON.stringify(at(state.config, 'tools.mcp') || [])); }

actions['mcp-add'] = (form) => {
  const name = form.querySelector('#mcp-name').value.trim();
  const words = splitCommand(form.querySelector('#mcp-command').value);
  if (!name || !words.length) { state.error = 'An MCP server needs a name and a command'; return render(); }
  const env = {};
  for (const pair of form.querySelector('#mcp-env').value.split(/\s+/).filter(Boolean)) {
    const at = pair.indexOf('=');
    if (at > 0) env[pair.slice(0, at)] = pair.slice(at + 1);
  }
  const servers = mcpServers().filter((s) => s.name !== name);
  servers.push({ name, command: words[0], args: words.slice(1), env, enabled: true });
  form.reset();
  configure({ tools: { mcp: servers } }).then(refreshMcp);
};
actions['mcp-remove'] = (button) => {
  const servers = mcpServers();
  servers.splice(Number(button.dataset.index), 1);
  configure({ tools: { mcp: servers } }).then(refreshMcp);
};
actions['mcp-toggle'] = (box) => {
  const servers = mcpServers();
  servers[Number(box.dataset.index)].enabled = box.checked;
  configure({ tools: { mcp: servers } }).then(refreshMcp);
};
function refreshMcp() {
  // A server starts on a thread of its own after a change; asked again in
  // a moment, it can say how that went.
  call('mcp.status').then((got) => { state.mcp = got; render(); }).catch(() => {});
  setTimeout(() => call('mcp.status').then((got) => { state.mcp = got; render(); }).catch(() => {}), 4000);
}

/// What Crucible fetches for its experts: each program, whether it is in the
/// kit, the machine has its own, or it is missing -- and the one button
/// that fetches what is.
function kitView() {
  const kit = state.kit;
  if (!kit) return '';
  const missing = kit.pieces.filter((p) => p.missing);
  const row = (p) => `<div class="order-row">
      <span class="order-name">${escape(p.label)} <span class="status">${escape(p.why)}</span></span>
      <span class="status">${p.fetched ? 'fetched by Crucible' : p.missing ? 'missing' : 'this machine has its own'}</span>
    </div>`;
  return `<h2 style="margin-top:1.8rem">WHAT EXPERTS USE</h2>
    <div class="hint" style="margin-bottom:.8rem">Missing ones go in Crucible's own folder.</div>
    <div class="field">${kit.pieces.map(row).join('')}</div>
    ${missing.length ? `<button class="action" data-act="kit-fetch">Fetch what is missing (${
      missing.map((p) => escape(p.label)).join(', ')})</button>` : ''}`;
}

actions['kit-fetch'] = () => guard(async () => {
  await call('kit.fetch');
  state.kit = await call('kit.status');
});

actions['process-stop'] = (button) => guard(async () => {
  await call('process.stop', { name: button.dataset.name });
  state.processes = (await call('processes')).processes;
});

// --- Server --------------------------------------------------------------------------------------------

/// A model on this machine, offered to other programs at an address in
/// OpenAI's shape. What it is doing comes with every snapshot, so the page
/// follows a request as it comes and goes. See src/serve/server.hpp.
function pageServer(c) {
  const conf = c.server || {};
  const s = state.snapshot.server || {};
  // A provider's model is the person's credit: other computers are let at it
  // only with a key, and without one the server stays on this machine.
  const held = conf.provider && conf.network && !conf.api_key;
  return `<h1>Server</h1>
    ${setting('server.enabled', 'On', 'bool', serverLine(s, !!conf.enabled))}
    <div class="field"><label for="server-model">Model</label>${serverModelSelect(c)}</div>
    <div class="field"><label for="server-embeddings">Embeddings</label>${serverEmbeddingsSelect(c)}</div>
    ${setting('server.port', 'Port', 'int', '')}
    ${setting('server.network', 'Serve on the local network', 'bool',
      held ? '<span class="tag">needs a key</span>' : '')}
    <div class="field"><label for="server-key">API key</label>
      <div class="row">
        <input id="server-key" type="password" data-path="server.api_key" data-change="set"
               autocomplete="off" spellcheck="false" placeholder="None" value="${escape(conf.api_key || '')}">
        <button class="action" data-act="server-key-new">New</button>
        ${conf.api_key ? serverCopy(conf.api_key) : ''}</div>
      <div class="hint">Empty is open.</div></div>
    ${setting('server.https', 'HTTPS', 'bool', '')}
    ${conf.https ? serverCertificate(conf, s) : ''}
    ${conf.enabled ? serverAddresses(s) : ''}
    ${serverRecent(s)}`;
}

/// HTTPS: a certificate and key of the person's, or none for one Crucible
/// makes for this machine and keeps. A client is given its file to trust, or
/// checks it by its SHA-256, which are shown once it serves with it. Its own
/// can be made anew, with a new key, as the API key can.
function serverCertificate(conf, s) {
  const file = (path, id, label, placeholder) => `<div class="field"><label for="${id}">${label}</label>
      <div class="row">
        <input id="${id}" data-path="${path}" data-change="set" spellcheck="false" autocomplete="off"
               placeholder="${placeholder}" value="${escape(at(state.config, path) || '')}">
        <button class="action" data-act="server-pick" data-path="${path}">Browse</button></div></div>`;
  const row = (label, text, more = '', shown = text) => `<div class="order-row">
        <span class="order-name">${label} <code class="wrap">${escape(shown)}</code></span>${more}${serverCopy(text)}</div>`;
  const serving = s.https && s.fingerprint;
  const renew = s.own_certificate ? '<button class="action" data-act="server-certificate-new">New</button>' : '';
  return `${file('server.certificate', 'server-certificate', 'Certificate', 'Self-signed')}
    ${conf.certificate ? file('server.certificate_key', 'server-certificate-key', 'Key', 'Same file') : ''}
    ${serving ? `<div class="field">${row('SHA-256', s.fingerprint, renew)}${
      s.own_certificate && s.certificate ? row('File', s.certificate, '', s.certificate_shown || s.certificate) : ''}</div>` : ''}`;
}

/// Whether it is running, in a word or two, and what a request waits for.
function serverLine(s, on) {
  if (!on) return 'Off';
  if (s.error) return `<span class="bad">${escape(s.error)}</span>`;
  if (!s.listening) return 'Starting';
  const queued = s.queued ? `, ${s.queued} queued` : '';
  if (!s.answering) return 'Running';
  if (!s.waiting) return 'Answering' + queued;
  return (s.waiting === 'loading' ? 'Loading' : `Waiting for ${escape(s.waiting)}`) + queued;
}

/// The delegator, the experts' models and the models folder: whatever on
/// this machine can answer. Then each provider's models, which spend the
/// person's credit, and so reach other computers only with a key.
function serverModelSelect(c) {
  const provider = at(c, 'server.provider') || '';
  const chosen = provider ? `${provider}|${at(c, 'server.model') || ''}` : at(c, 'server.model') || '';
  const delegator = fileName(at(c, 'router.model'));
  const names = {};
  for (const e of state.snapshot.experts || []) names[e.id] = e.name;
  const seats = (c.experts || []).filter((x) => x.model && !x.provider);
  const files = (state.models ? state.models.models : []).filter((m) => !cannotRun(m));
  // The first option with the chosen value is the one shown: a model an
  // expert has is listed under the expert and again in the folder.
  let shown = false;
  const option = (value, label) => {
    const on = !shown && value === chosen;
    shown = shown || on;
    return `<option value="${escape(value)}"${on ? ' selected' : ''}>${escape(label)}</option>`;
  };
  let html = option('', delegator ? `Delegator (${delegator})` : 'Delegator (none)');
  if (seats.length) {
    html += `<optgroup label="Experts">${seats.map((x) =>
      option(x.model, `${names[x.id] || x.id}: ${fileName(x.model)}`)).join('')}</optgroup>`;
  }
  if (files.length) {
    html += `<optgroup label="Models folder">${files.map((m) =>
      option(m.name, `${m.name} (${bytes(m.bytes)})`)).join('')}</optgroup>`;
  }
  for (const p of (state.providers ? state.providers.providers : [])) {
    const offered = p.models.slice();
    const named = provider === p.id ? at(c, 'server.model') || '' : '';
    if (named && !offered.includes(named)) offered.unshift(named);
    if (offered.length) {
      html += `<optgroup label="${escape(p.name)} (others need a key)">${
        offered.map((m) => option(`${p.id}|${m}`, m)).join('')}</optgroup>`;
    }
  }
  // A provider's model while the providers are still being read, or once its
  // provider is gone, is no file: it is said by whose it is. A file is said
  // to be missing only once the folder has been read.
  if (chosen && !shown) {
    const model = splitModel(chosen).model;
    html += option(chosen, provider ? `${model} (${providerName(provider)})`
                         : state.models ? `${fileName(model)} (not in the models folder)` : fileName(model));
  }
  return `<select id="server-model" data-change="server-model">${html}</select>`;
}

/// What /v1/embeddings answers with when a request names no model: the
/// model served, or one from the folder, an embedding model as a rule.
function serverEmbeddingsSelect(c) {
  const chosen = at(c, 'server.embeddings') || '';
  const files = (state.models ? state.models.models : []).filter(isGguf);
  const option = (value, label) =>
    `<option value="${escape(value)}"${value === chosen ? ' selected' : ''}>${escape(label)}</option>`;
  let html = option('', 'The model served');
  if (files.length) {
    html += `<optgroup label="Models folder">${files.map((m) =>
      option(m.name, `${m.name} (${bytes(m.bytes)})`)).join('')}</optgroup>`;
  }
  if (chosen && !files.some((m) => m.name === chosen)) {
    html += option(chosen, state.models ? `${fileName(chosen)} (not in the models folder)` : fileName(chosen));
  }
  return `<select id="server-embeddings" data-change="server-embeddings">${html}</select>`;
}

/// Where other programs reach it: this machine, and the network when it
/// serves there, each by IPv4 and by IPv6 where it listens on both.
function serverAddresses(s) {
  const where = s.addresses || {};
  const six = ' <span class="tag">IPv6</span>';
  const rows = [['This machine', where.local], ['This machine' + six, where.local6], ['Network', where.network],
                ['Network' + six, where.network6]].filter(([, url]) => url);
  if (!rows.length) return '';
  // What another computer is given: this machine's address on the network
  // and the port, plainly, as an app's host and port fields ask for them.
  // Shown with the network off too, marked so, to be read off before then.
  const hosts = [s.lan ? `${s.lan}:${s.port}` : '', s.lan6 ? `[${s.lan6}]:${s.port}` : ''].filter(Boolean);
  const reach = hosts.map((host) => `<div class="order-row">
        <span class="order-name">IP and port <code>${escape(host)}</code>${
          s.network ? '' : ' <span class="tag">off</span>'}</span>${s.network ? serverCopy(host) : ''}</div>`).join('');
  return `<h2 style="margin-top:1.8rem">ADDRESSES</h2>
    <div class="field">${rows.map(([label, url]) => `<div class="order-row">
        <span class="order-name">${label} <code>${escape(url)}</code></span>${serverCopy(url)}</div>`).join('')}${reach}</div>`;
}

/// The last requests: when, which model, the tokens each way, how long.
function serverRecent(s) {
  const recent = s.recent || [];
  if (!recent.length) return '';
  const time = (seconds) => new Date(seconds * 1000).toLocaleTimeString([], { hour: '2-digit', minute: '2-digit',
                                                                             second: '2-digit' });
  const took = (ms) => (ms < 1000 ? `${ms} ms` : `${(ms / 1000).toFixed(1)} s`);
  return `<h2 style="margin-top:1.8rem">RECENT</h2>
    <div class="field">${recent.map((r) => `<div class="order-row" title="${escape(r.from || '')}">
        <span class="order-name">${escape(time(r.at))} <code>${escape(r.model || 'refused')}</code></span>
        <span class="status">${r.status === 200 ? apart(`${r.prompt} in`, `${r.completion} out`, took(r.ms))
                                                : `<span class="bad">${r.status}</span>`}</span></div>`).join('')}</div>`;
}

/// A button that copies `text`, and says so for a moment.
const serverCopy = (text) => `<button class="action" data-act="server-copy" data-text="${escape(text)}">${
  state.open.copied === text ? 'Copied' : 'Copy'}</button>`;

actions['server-model'] = (e) => configure({ server: splitModel(e.value) });
actions['server-embeddings'] = (e) => configure({ server: { embeddings: e.value } });

/// The certificate or its key, chosen from the files on this machine.
actions['server-pick'] = async (button) => {
  const path = button.dataset.path;
  const chosen = await pickPath({ title: path === 'server.certificate' ? 'Choose the certificate' : 'Choose its key' });
  if (chosen) await configure(patchOf(path, chosen));
};

actions['server-copy'] = (button) => {
  const text = button.dataset.text || '';
  const said = () => {
    state.open.copied = text;
    render();
    setTimeout(() => {
      if (state.open.copied === text) { state.open.copied = null; render(); }
    }, 1200);
  };
  if (navigator.clipboard && navigator.clipboard.writeText) {
    navigator.clipboard.writeText(text).then(said, () => {});
    return;
  }
  // A webview that keeps the clipboard from the page: the old way.
  const area = document.createElement('textarea');
  area.value = text;
  document.body.appendChild(area);
  area.select();
  try { if (document.execCommand('copy')) said(); } finally { area.remove(); }
};

/// A new key, random, to paste into whatever will call the server. The old
/// one stops working, so that is asked first.
actions['server-key-new'] = async () => {
  if (at(state.config, 'server.api_key')) {
    const sure = await confirmIt({ title: 'Make a new key?', body: 'The old one stops working.',
                                   yes: 'New key', no: 'Keep' });
    if (!sure) return;
  }
  const random = new Uint8Array(24);
  crypto.getRandomValues(random);
  const key = 'sk-crucible-' + Array.from(random, (b) => b.toString(16).padStart(2, '0')).join('');
  await configure({ server: { api_key: key } });
};

/// Crucible's own certificate made anew, with a new key, and served at once.
/// A client given the old one stops trusting the server, so that is asked
/// first. The new SHA-256 comes with the next snapshot.
actions['server-certificate-new'] = async () => {
  const sure = await confirmIt({ title: 'Make a new certificate?', body: 'Clients given the old one stop trusting it.',
                                 yes: 'New certificate', no: 'Keep' });
  if (!sure) return;
  await guard(() => call('server.certificate.new'));
};

// --- About -----------------------------------------------------------------------------------------------

/// Crucible's own source, as a project like any other: open it, build on
/// it, rebuild it and start the result. See app/self_source.hpp.
function selfView() {
  const me = state.self;
  if (!me) return '';
  if (!me.found) {
    return `<h2 style="margin-top:1.8rem">CRUCIBLE'S OWN SOURCE</h2>
      <p class="lede">${escape(me.why || 'Not found.')}</p>
      <div class="hint">Clone Crucible's source, or choose a checkout.</div>
      <div class="row" style="margin-top:.6rem"><button class="action" data-act="self-choose">Choose its folder</button></div>`;
  }
  const status = me.rebuilding ? 'Rebuilding...' : me.status === 0 ? 'Built.' : me.status > 0 ? 'The build failed.' : '';
  return `<h2 style="margin-top:1.8rem">CRUCIBLE'S OWN SOURCE</h2>
    <p class="lede">${escape(me.root)}</p>
    <div class="row" style="margin-top:.6rem">
      <button class="action" data-act="self-open">Open it as a project</button>
      <button class="action" data-act="self-rebuild" ${me.rebuilding ? 'disabled' : ''}>Rebuild</button>
      <button class="action" data-act="self-restart" ${me.rebuilding || me.status !== 0 ? 'disabled' : ''}
              title="${me.status === 0 ? 'Start the new build and close this one' : 'Rebuild first'}">Restart into it</button>
      <span class="status">${escape(status)}</span></div>
    ${me.log ? codeBlock(me.log, 'shell') : ''}`;
}

actions['self-open'] = () => guard(async () => {
  if (!(await leavingCode())) return;
  await call('project.open', { path: state.self.root });
  enter('chat');
});
actions['self-rebuild'] = () => guard(async () => {
  await call('self.rebuild');
  watchRebuild();
});
actions['self-restart'] = () => guard(() => call('self.restart'));
actions['self-choose'] = () => guard(async () => {
  const chosen = await pickPath({ folder: true, title: 'Choose Crucible\'s source folder', start: '' });
  if (!chosen) return;
  await configure({ ui: { source_dir: chosen } });
  state.self = await call('self.source');
});

/// Follow a rebuild until it ends.
async function watchRebuild() {
  try {
    state.self = await call('self.source');
  } catch (error) {
    state.error = error.message;
    return render();
  }
  render();
  if (state.self.rebuilding) setTimeout(watchRebuild, 1500);
}

function pageAbout() {
  const a = state.about;
  if (!a) return '<h1>About</h1><p class="lede">Reading...</p>';
  const u = a.update;
  const status = u.available
    ? `<p class="ok">Crucible ${escape(u.latest)} is available.</p>
       ${u.installable ? updateLine() : `<p class="lede"><code>${escape(u.command)}</code></p>`}
       <p class="lede">${escape(u.page)}</p>`
    : u.latest ? `<p class="lede">Up to date.</p>`
               : '<p class="lede">Not checked yet.</p>';
  const files = [['Configuration', a.files.config], ['Models', a.files.models],
                 ['Runtimes', a.files.runtimes], ['Python', a.files.python],
                 ['Projects and history', a.files.projects], ['Everything else', a.files.data],
                 ['Log', a.files.log], ['Crash reports', a.files.crashes]]
    .filter(([, path]) => path);
  return `<h1>About</h1><p class="lede">A local AI lab.</p>
    <div class="card"><div class="title"><strong>Crucible ${escape(a.version)}</strong></div>
      ${status}
      <div class="row">${u.available && u.installable
        ? `<button class="action primary" data-act="update-install" ${updating() ? 'disabled' : ''}>Update now</button>` : ''}
        <button class="action" data-act="update-check">${
        state.open.checking ? 'Asking...' : 'Check now'}</button></div></div>
    ${setting('ui.check_updates', 'Check for new versions', 'bool', 'Daily, from GitHub.')}
    ${setting('ui.prereleases', 'Pre-releases', 'bool', '', { change: 'update-channel' })}
    ${selfView()}
    <h2 style="margin-top:1.8rem">WHAT LEAVES THIS MACHINE</h2>
    <p class="lede">The version check, web searches, model searches and downloads, first-start
      downloads, base models for training, and prompts to providers.</p>
    <h2 style="margin-top:1.8rem">FILES</h2>
    <div class="runtime-detail" style="border:0;padding:0">${files.map(([label, path]) =>
      `<div><span>${label}</span>${escape(path)}</div>`).join('')}</div>
    <h2 style="margin-top:1.8rem">TRUSTED FOLDERS</h2>
    ${a.trusted.length ? a.trusted.map((f) => `<div class="hint">${escape(f)}</div>`).join('')
                       : '<p class="lede">None.</p>'}
    <div class="row" style="margin-top:.8rem"><button class="action" data-act="trust-clear"${
      a.trusted.length ? '' : ' disabled'}>Clear trusted folders</button></div>`;
}

/// Forget every trusted folder: each is asked about again when it is next
/// opened. The project open now stays open.
actions['trust-clear'] = async () => {
  const sure = await confirmIt({ title: 'Clear trusted folders?',
    body: 'Each folder is asked about again the next time it is opened.', yes: 'Clear', no: 'Keep' });
  if (sure) await guard(async () => {
    await call('trust.clear');
    state.about = await call('about');
  });
};

/// Whether an update is on its way.
const updating = () => ['asking', 'downloading', 'starting'].includes((state.updating || {}).phase);

/// Where an update has got, under its button.
function updateLine() {
  const p = state.updating;
  if (!p || p.phase === 'idle') {
    return '<p class="lede">Crucible restarts to install it.</p>';
  }
  if (p.phase === 'failed') return `<p class="bad">${escape(p.error)}</p>`;
  if (p.phase === 'downloading') {
    return `<p class="lede">Downloading ${bytes(p.done)}${p.total ? ` of ${bytes(p.total)}` : ''}</p>`;
  }
  return `<p class="lede">${p.phase === 'asking' ? 'Finding the download' : 'Closing to install'}</p>`;
}

/// Follow an update until Crucible closes for it, or it fails.
async function watchUpdate() {
  try {
    state.updating = await call('update.progress');
  } catch (error) {
    state.updating = { phase: 'failed', error: error.message };
  }
  render();
  if (updating()) setTimeout(watchUpdate, 700);
}

actions['update-install'] = () => guard(async () => {
  await call('update.install');
  await watchUpdate();
});

actions['update-check'] = () => guard(async () => {
  state.open.checking = true; render();
  try { await call('update.check'); state.about = await call('about'); }
  finally { state.open.checking = false; }
});

/// The Pre-releases box. What the last check found was the newest of the
/// other kind, so it is asked again at once, unless checking is off.
actions['update-channel'] = async (element) => {
  await configure(patchOf(element.dataset.path, valueOf(element)));
  if (at(state.config, 'ui.check_updates')) return actions['update-check']();
  return guard(async () => { state.about = await call('about'); });
};

// --- the view ------------------------------------------------------------------------------------------------

views.settings = () => {
  const c = state.config;
  const page = !c ? '<p class="lede">Reading...</p>' : ({
    general: pageGeneral, experts: pageExperts, providers: pageProviders,
    generation: pageGeneration, hardware: pageHardware, runtimes: pageRuntimes,
    training: pageTraining, tools: pageTools, server: pageServer, about: pageAbout,
  }[state.settingsPage] || pageGeneral)(c);
  return sideView() + `<div class="settings">
      <div class="settings-nav">${SETTINGS_PAGES.map(([id, label]) =>
        `<button data-act="settings-page" data-page="${id}"
                 aria-current="${state.settingsPage === id}">${label}</button>`).join('')}</div>
      <div class="settings-page">${page}</div>
    </div>`;
};

/// What Settings fetches when it opens. All of it at once, each on its own:
/// the pages share most of it, and none of it holds up the others.
entering.settings = () => {
  need('models', 'models');
  need('fonts', 'fonts');
  need('providers', 'providers');
  // Asked again every time, not kept from the start: the empty chat asks at
  // startup, before the engine has loaded any runtime, and that answer --
  // every runtime idle, driving nothing -- is wrong a second later.
  need('runtimes', 'runtimes', true);
  call('llama.versions').then((got) => { state.llama = got; render(); followLlama(); }).catch(() => {});
  call('mlx.versions').then((got) => { state.mlx = got; render(); followLlama(); }).catch(() => {});
  call('runners.list').then((got) => { state.runners = got; render(); followRunners(); return lookForRunners(); })
    .catch(() => {});
  need('devices', 'devices');
  need('trainer', 'trainer');
  need('flavors', 'trainer.flavors');
  need('about', 'about', true);
  need('build', 'runtime.progress', true);
  need('install', 'trainer.progress', true);
  call('processes').then((got) => { state.processes = got.processes; render(); }).catch(() => {});
  call('kit.status').then((got) => { state.kit = got; render(); }).catch(() => {});
  call('mcp.status').then((got) => { state.mcp = got; render(); }).catch(() => {});
  call('self.source').then((got) => { state.self = got; render(); }).catch(() => {});
};

/// Follow a long install while one is running.
///
/// The installers poke the window as they go, and that arrives here as a
/// snapshot. So this asks how the job is doing each time one lands, and when
/// the job ends it rereads whatever the job changed.
let watching = false;
async function watchInstalls() {
  if (watching) return;
  const building = state.build && state.build.running;
  const installing = state.install && state.install.running;
  if (!building && !installing) return;
  watching = true;
  try {
    if (building) {
      state.build = await call('runtime.progress');
      if (!state.build.running) refreshRuntimes();
    }
    if (installing) {
      state.install = await call('trainer.progress');
      if (!state.install.running) need('trainer', 'trainer', true);
    }
  } catch (e) { /* asked again on the next snapshot */ }
  watching = false;
  render();
}
onSnapshot.push(watchInstalls);
