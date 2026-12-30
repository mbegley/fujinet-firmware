(() => {
  const panel = document.getElementById('sql-databases');
  if (!panel) return;

  const status = panel.querySelector('[role=status]');
  const refresh = panel.querySelector('button');
  const details = panel.querySelector('dl');
  const table = panel.querySelector('table');
  const rows = table.querySelector('tbody');
  const toggle = document.getElementById('experimental');
  const catalog = {
    disabled: 'Managed catalog disabled.',
    missing: 'No catalog directory configured.',
    invalid: 'Catalog directory unavailable or not private.',
    incomplete: 'Cannot list catalog. Check access and limits (16 databases, 128 directory entries).',
    ready: 'Managed catalog available.'
  };
  const access = {
    'fixed-read': 'Fixed read only',
    'read-only': 'Read only',
    'confirmed-write': 'Writes with confirmed open',
    'console-only': 'Console only',
    disabled: 'Disabled',
    unavailable: 'Unavailable'
  };

  function field(label, value) {
    const term = document.createElement('dt');
    term.textContent = label;
    const description = document.createElement('dd');
    description.textContent = value;
    details.append(term, description);
  }

  function render(data) {
    if (data.state !== 'running') {
      status.textContent = {
        disabled: 'SQL support is disabled in this firmware build.',
        unconfigured: 'SQL support is installed. No service is configured.',
        stopped: 'The database service has stopped.',
        busy: 'Database worker busy. Refresh to try again.'
      }[data.state] || 'Database status unavailable.';
      return;
    }

    status.textContent = 'Service running. ' + catalog[data.catalog];
    field('Q: service', data.query ? 'Enabled' : data.invalidLimits ? 'Disabled by invalid result limits' : 'Disabled');
    if (data.query) {
      field('Result limits', data.maxRows + ' rows × ' + data.maxColumns + ' columns');
      field('Snapshot limits', data.snapshotBytes / 1024 + ' KiB each, ' + data.poolBytes / 1024 + ' KiB shared');
      field('Idle / upload timeout', data.idleMinutes + ' / ' + data.uploadMinutes + ' min');
      field('Q: managed grants', [
        data.managed && 'Read', data.managedWrites && 'Write', data.catalogAdmin && 'Create and drop'
      ].filter(Boolean).join(', ') || 'None');
    }
    field('SQL Manager', !data.console ? 'Disabled' : data.consoleWrites ? 'Disposable writes' : 'Read only');
    field('Console catalog', data.consoleCatalog ? 'Configured' : 'Disabled');

    for (const db of data.databases) {
      const tr = rows.insertRow();
      for (const value of [db.name, db.kind, access[db.access]]) {
        tr.insertCell().textContent = value;
      }
    }
    table.hidden = !rows.rows.length;
    if (data.catalog === 'ready' && !data.databases.some(db => db.kind === 'managed')) {
      status.textContent += ' No eligible managed databases.';
    }
  }

  const admin = document.getElementById('sql-admin');
  const message = document.getElementById('sql-message');
  const endpoint = '/api/v1/sql/admin';
  const labels = {
    enabled: 'Enable service', root: 'Private directory', managed: 'Q managed read',
    writes: 'Q managed write', catalog: 'Q create/drop', rows: 'Result rows',
    columns: 'Columns', idle: 'Idle minutes', upload: 'Upload minutes'
  };

  function element(parent, tag, text = '') {
    const node = document.createElement(tag);
    node.textContent = text;
    parent.append(node);
    return node;
  }

  async function settings(id) {
    for (let attempt = 0; attempt < 40; attempt++) {
      const response = await fetch(endpoint, {cache: 'no-store', mode: 'same-origin'});
      if (!response.ok) throw new Error('Administration unavailable. Reload to sign in.');
      const data = await response.json();
      if (response.status === 200 && (!id || data.operations.some(op => op.id === id))) return data;
      await new Promise(resolve => setTimeout(resolve, 250));
    }
    throw new Error('Outcome unknown. Refresh to check recent operations before retrying.');
  }

  async function submit(change, scope, confirmation = '') {
    const id = Array.from(crypto.getRandomValues(new Uint8Array(12)), n => n.toString(16).padStart(2, '0')).join('');
    message.textContent = 'Checking changes…';
    admin.querySelectorAll('button').forEach(button => { button.disabled = true; });
    try {
      const response = await fetch(endpoint, {
        method: 'POST', mode: 'same-origin', cache: 'no-store',
        headers: {'Content-Type': 'application/json', 'X-FujiNet-SQL': '1'},
        body: JSON.stringify({...change, id, confirmation})
      });
      if (!response.ok) throw new Error('Request rejected. Check settings, refresh and verify your session.');
      const data = await settings(id);
      const op = data.operations.find(item => item.id === id);
      const counts = op.connections + ' connections, ' + op.dirty + ' dirty results, ' +
        op.transactions + ' transactions, ' + op.uploads + ' uploads, ' + op.receipts + ' unresolved outcomes.';
      message.textContent = scope + ' — ' + op.state + '. ' + counts;
      if (op.state === 'conflict' && op.confirmation && !confirmation &&
          confirm(scope + '\n' + counts + '\nDiscard affected unsaved changes and roll back transactions? This cannot be undone.')) {
        return submit(change, scope, op.confirmation);
      }
      await load();
    } catch (error) {
      message.textContent = error.message + ' Operation ' + id;
    }
  }

  function controls(data) {
    admin.replaceChildren();
    if (data.damaged) {
      element(admin, 'p', 'SQL configuration unavailable. Check the private settings file and root before restarting.');
      return;
    }
    if (data.restart) element(admin, 'p', 'Restart required. ' + (data.blocked ? 'Application access paused.' : ''));
    if (data.overrides.length) element(admin, 'p', 'Startup environment: ' + data.overrides.join(', '));
    const form = element(admin, 'form');
    const box = element(form, 'fieldset');
    box.disabled = data.restart;
    element(box, 'legend', 'Saved settings · revision ' + data.saved.revision);
    element(box, 'p', 'Service and directory changes require a restart. Use an existing owner-only directory outside SD and web files.');
    const inputs = {};
    for (const [key, label] of Object.entries(labels)) {
      const row = element(box, 'label', label);
      const input = inputs[key] = element(row, 'input');
      const value = data.saved[key];
      if (typeof value === 'boolean') {
        input.type = 'checkbox';
        input.checked = value;
      } else {
        input.value = value;
        if (typeof value === 'number') {
          input.type = 'number';
          input.min = 1;
          input.max = {rows: 32768, columns: 32}[key] || 65535;
          input.required = true;
        } else input.maxLength = 512;
      }
      element(row, 'small', 'Effective: ' + (data.effective[key] === '' ? 'unset' : data.effective[key]));
    }
    element(box, 'button', 'Save settings').type = 'submit';
    form.onsubmit = event => {
      event.preventDefault();
      const change = {revision: data.saved.revision};
      const summary = [];
      for (const [key, input] of Object.entries(inputs)) {
        change[key] = input.type === 'checkbox' ? input.checked : input.type === 'number' ? input.valueAsNumber : input.value;
        if (change[key] !== data.saved[key]) summary.push(labels[key] + ' → ' + change[key]);
      }
      if (summary.length) submit(change, 'Entire SQL service · ' + summary.join(', '));
    };
    for (const policy of data.policies) {
      const group = element(admin, 'fieldset');
      group.disabled = data.restart || !policy.identity;
      element(group, 'legend', policy.name);
      const select = element(element(group, 'label', 'Local policy'), 'select');
      for (const [value, label] of [['disabled','Disabled'], ['read','Read only'], ['write','Read/write']]) {
        element(select, 'option', label).value = value;
      }
      select.value = policy.access;
      element(group, 'button', 'Apply policy').onclick = () => submit({
        ...policy, access: select.value, revision: data.saved.revision
      }, policy.name + ' → ' + select.selectedOptions[0].text);
    }
    if (data.operations.length) {
      const recent = element(admin, 'details');
      element(recent, 'summary', 'Recent operations');
      for (const op of data.operations) element(recent, 'p', op.id + ' · ' + op.state);
    }
  }

  async function load() {
    if (refresh.disabled || !toggle.checked) return;
    refresh.disabled = true;
    admin.replaceChildren();
    details.replaceChildren();
    rows.replaceChildren();
    table.hidden = true;
    status.textContent = 'Checking database service…';
    try {
      for (let attempt = 0; attempt < 4; ++attempt) {
        const response = await fetch('/api/v1/sql', {
          headers: {Accept: 'application/json'}, cache: 'no-store', mode: 'same-origin'
        });
        if (response.status === 401) {
          status.textContent = 'Session expired. Reload this page to sign in.';
          return;
        }
        if (!response.ok && response.status !== 503) throw new Error();
        const data = await response.json();
        if (data.state !== 'busy' || attempt === 3) {
          render(data);
          if (data.compiled && ['running', 'unconfigured'].includes(data.state)) controls(await settings());
          return;
        }
        await new Promise(resolve => setTimeout(resolve, 200));
      }
    } catch {
      status.textContent = 'Could not read database status. Refresh to try again.';
    } finally {
      refresh.disabled = false;
    }
  }

  refresh.addEventListener('click', load);
  toggle.addEventListener('change', load);
  window.addEventListener('load', load);
})();
