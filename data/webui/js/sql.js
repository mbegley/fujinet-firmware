(() => {
  const panel = document.getElementById('sql-databases');
  if (!panel) return;

  const status = panel.querySelector('[role=status]');
  const manage = panel.querySelector('.settings-footer button');
  let loading = false;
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
    if (manage) manage.hidden = !data.compiled;
    if (data.state !== 'running') {
      status.textContent = {
        disabled: 'SQL support is disabled in this firmware build.',
        unconfigured: 'SQL support is installed. No service is configured.',
        stopped: 'The database service has stopped.',
        busy: 'Database worker busy. Refresh to try again.'
      }[data.state] || 'Database status unavailable.';
      return;
    }

    status.textContent = data.blocked ? 'Paused until restart' : data.query ? 'Yes' : 'No';
    if (data.restart && !data.blocked) status.textContent += ' · restart needed';
    if (!admin) return;
    status.textContent = 'Service running. ' + catalog[data.catalog] + ' Q: ' + status.textContent;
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

    field('Remote SQL', 'Disabled · not implemented');
  }

  function list(data, config) {
    const partial = ['invalid', 'missing', 'incomplete'].includes(data.catalog);
    table.caption.textContent = data.databases.length + ' listed' + (partial ? ' · incomplete catalog' : ' databases');
    table.hidden = false;
    for (const db of data.databases) {
      const tr = rows.insertRow();
      const name = tr.insertCell();
      if (config && db.kind === 'managed') {
        const link = element(name, 'a', db.name);
        link.href = '/sql-schema?db=' + encodeURIComponent(db.name);
      } else name.textContent = db.name;
      if (db.kind !== 'managed') element(name, 'small', admin ? (db.kind === 'legacy' ? 'Legacy demo' : 'Configured alias') : ' · alias');
      const level = {'fixed-read': 'RO', 'read-only': 'RO', 'confirmed-write': 'R/W',
        'console-only': data.consoleWrites && db.policy !== 'read' ? 'R/W' : 'RO'};
      const mode = data.blocked ? 'Paused' : (level[db.access] || access[db.access]);
      for (const value of [db.bytes == null ? '—' : db.bytes.toLocaleString(), mode, db.tables ?? '—']) {
        tr.insertCell().textContent = value;
      }
      if (!config) continue;
      const cell = tr.insertCell();
      const policy = config.policies.find(entry => entry.name === db.name);
      if (!policy) {
        cell.textContent = 'Configured at startup';
        continue;
      }
      const locked = config.restart || config.damaged || !policy.identity;
      const select = element(cell, 'select');
      select.setAttribute('aria-label', db.name + ' local policy');
      for (const [value, label] of [['disabled','Disabled'], ['read','Read only'], ['write','Read/write']]) {
        element(select, 'option', label).value = value;
      }
      select.value = policy.access;
      select.disabled = locked;
      const apply = element(cell, 'button', 'Apply policy');
      apply.disabled = locked;
      apply.onclick = () => submit({...policy, revision: config.saved.revision, access: select.value},
        db.name + ' → ' + select.selectedOptions[0].text);
      const target = {name: db.name, identity: policy.identity, revision: config.saved.revision};
      const rename = element(cell, 'button', 'Rename');
      const drop = element(cell, 'button', 'Drop');
      rename.disabled = drop.disabled = locked || !config.lifecycle;
      rename.onclick = () => {
        const destination = prompt('New name for ' + db.name);
        if (destination && destination !== db.name && validName(destination)) {
          submit({...target, action: 'rename', destination}, 'Rename ' + db.name + ' to ' + destination);
        }
      };
      drop.onclick = () => {
        const typed = prompt('Permanently delete ' + db.name + ' and all its data? Type ' + db.name + ' to confirm.');
        if (typed === db.name) submit({...target, action: 'drop', confirmDrop: typed}, 'Drop ' + typed);
      };
    }
  }

  function validName(name) {
    if (/^[a-z][a-z0-9_]{0,15}$/.test(name) && !['demo','books','archive'].includes(name)) return true;
    message.textContent = 'Use 1–16 lowercase letters, digits or underscores, starting with a letter. Choose a non-reserved name.';
    return false;
  }

  const actions = document.getElementById('sql-actions');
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
    const buttons = [...panel.querySelectorAll('button:enabled')];
    buttons.forEach(button => { button.disabled = true; });
    try {
      const response = await fetch(change.action ? '/api/v1/sql/catalog' : endpoint, {
        method: 'POST', mode: 'same-origin', cache: 'no-store',
        headers: {'Content-Type': 'application/json', 'X-FujiNet-SQL': '1'},
        body: JSON.stringify({...change, id, confirmation})
      });
      if (!response.ok) throw new Error(({401:'Sign in again.',403:'Reload this page from the device address.',
        409:'Another operation is active. Check recent operations before retrying.',
        400:'Settings rejected. Check the values and private directory (512 bytes maximum).',
        503:'Worker unavailable. Verify settings before retrying.'})[response.status] || 'Request rejected.');
      const data = await settings(id);
      const op = data.operations.find(item => item.id === id);
      if (!change.action && !change.name && !['restart','complete','conflict'].includes(op.state)) {
        const reasons = {
          absolute:'Enter the absolute path to an existing directory.',
          directory:'Directory missing or inaccessible. Create it first and check access.',
          canonical:'Use the full directory path without symbolic links, dot segments or a trailing slash.',
          access:'Grant the firmware user read, write and search permissions on this directory.',
          private:'The firmware user must own the directory. Remove group and other access (chmod 700).',
          overlap:'Keep storage separate from SD, web files and the configuration file.'
        };
        const errors = {invalid:'Check the settings and storage limits.',stale:'Settings changed. Reload before retrying.',
          failed:'Could not save the SQL settings file. Check configuration directory permissions and free space.',
          expired:'The worker did not start in time. Try again.',unresolved:'Reconcile outstanding writes before saving.',
          uncertain:'Save outcome uncertain. Stop and verify the settings file before restarting.'};
        const reason = reasons[op.reason];
        message.textContent = (reason || errors[op.state] || 'Check current settings before retrying.') +
          (['invalid','failed','expired'].includes(op.state) ? ' Saved settings were retained.' : '');
        if (reason) {
          const input = admin.querySelector('#sql-root');
          input.setAttribute('aria-invalid','true');
          input.focus();
        }
        message.scrollIntoView({block:'center'});
        return;
      }
      const counts = op.connections + ' connections, ' + op.dirty + ' dirty results, ' +
        op.transactions + ' transactions, ' + op.uploads + ' uploads, ' + op.receipts + ' unresolved outcomes.';
      const detail = {unavailable: 'Check the name, capacity and file identity', stale: 'Refresh and try again',
        uncertain: 'Stop and inspect the catalog before restarting', unresolved: 'Confirm the previous application operation first'};
      message.textContent = scope + ' — ' + (detail[op.state] || op.state) + '. ' + counts +
        (op.discarded ? ' Affected sessions were closed and unsaved work was discarded.' : '');
      if (op.state === 'conflict' && op.confirmation && !confirmation &&
          confirm(scope + '\n' + counts + '\nClose affected sessions, discard unsaved changes and roll back transactions? This cannot be undone.')) {
        return submit(change, scope, op.confirmation);
      }
      if (op.state === 'conflict') return;
      if (!change.action && !change.name)
        message.textContent = op.state === 'restart' ? 'Settings saved. Restart FujiNet to use them.' :
          'Settings saved. Check effective values for startup overrides.';
      await load();
    } catch (error) {
      message.textContent = error.message + ' Operation ' + id;
      message.scrollIntoView({block:'center'});
    } finally {
      buttons.forEach(button => { button.disabled = false; });
    }
  }

  function controls(data, summary) {
    admin.replaceChildren();
    if (data.damaged) {
      element(admin, 'p', 'SQL configuration unavailable. Check the private settings file and root before restarting.');
      return;
    }
    if (data.active) {
      const job = data.active;
      element(admin,'p','Table change '+job.id+' · '+job.phase+' · '+job.rows+' rows. Refresh for updates.');
      element(admin,'a','Follow job').href = '/sql-schema?job='+encodeURIComponent(job.id);
      if (job.phase!=='committing') {
        const stop = element(admin,'button','Cancel job');
        stop.onclick = async () => {
          stop.disabled = true;
          try {
            const reply = await fetch('/api/v1/sql/schema',{method:'POST', mode:'same-origin',
              headers:{'Content-Type':'application/json','X-FujiNet-SQL':'1'},
              body:JSON.stringify({action:'cancel',id:job.id})});
            message.textContent = reply.status===202 ? 'Cancellation requested. Refresh to verify rollback.' :
              'Check recent operations. The job may already have finished.';
          } catch { message.textContent = 'Outcome unknown. Refresh and verify.'; }
        };
      }
    }
    if (data.restart) element(admin, 'p', 'Restart required. ' + (data.blocked ? 'Application access paused.' : ''));
    if (data.overrides.length) element(admin, 'p', 'Startup environment: ' + data.overrides.join(', '));
    element(actions, 'p', 'Size is the main file only. Counts exclude internal tables and are unavailable for databases with virtual tables. Locked and WAL files may be omitted. R/W requires a permitted writable open.');
    if (!data.lifecycle && !data.restart) {
      const guide = element(actions,'div');
      guide.className = 'sql-storage-guide';
      const issue = !data.saved.enabled ? 'Enable the SQL service and set a private directory for managed databases.' :
        !data.effective.root ? 'Set a private directory for managed databases.' :
        summary.catalog === 'incomplete' ? catalog.incomplete :
        'Check directory ownership, permissions and separation from SD and web files.';
      element(guide,'p',issue + ' Startup aliases stay separate. Q grants control Atari access. Administration works without them.');
      const setup = element(guide,'button','Configure Database Storage');
      setup.type = 'button';
      setup.onclick = () => {
        box.scrollIntoView({block:'start'});
        inputs.root.focus({preventScroll:true});
      };
    }
    const create = element(actions, 'form');
    const input = element(element(create, 'label', 'New database '), 'input');
    input.maxLength = 16;
    input.required = true;
    const add = element(create, 'button', 'Create Database');
    input.disabled = add.disabled = !data.lifecycle;
    create.onsubmit = event => {
      event.preventDefault();
      if (validName(input.value)) submit({action:'create', destination:input.value, revision:data.saved.revision}, 'Create ' + input.value);
    };
    if (!data.lifecycle) element(actions, 'p', 'Creation requires an enabled service and an available private directory outside SD and web storage.');
    element(actions, 'button', 'Import Data · coming later').disabled = true;
    const form = element(admin, 'form');
    const box = element(form, 'fieldset');
    box.disabled = data.restart;
    element(box, 'legend', 'Saved settings · revision ' + data.saved.revision);
    element(box, 'p', 'Service and directory changes require a restart. Use an existing owner-only directory outside SD and web files.');
    const inputs = {};
    for (const [key, label] of Object.entries(labels)) {
      if (key === 'enabled') {
        const row = element(box, 'div', label);
        row.className = 'switch';
        const group = element(row, 'div');
        group.className = 'radio-container';
        for (const option of ['Yes', 'No']) {
          const radio = element(group, 'input');
          radio.type = 'radio';
          radio.id = 'service-' + option;
          radio.name = 'enabled';
          radio.checked = data.saved.enabled === (option === 'Yes');
          const text = element(group, 'label', option);
          text.className = 'r-yes-no';
          text.htmlFor = radio.id;
          if (option === 'Yes') inputs.enabled = radio;
        }
        element(row, 'small', 'Effective: ' + (data.effective.enabled ? 'Yes' : 'No'));
        continue;
      }
      const row = element(box, 'label', label);
      const input = inputs[key] = element(row, 'input');
      if (key === 'root') {
        input.id = 'sql-root';
        input.setAttribute('aria-describedby','sql-message');
        input.oninput = () => input.removeAttribute('aria-invalid');
      }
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
        change[key] = ['radio','checkbox'].includes(input.type) ? input.checked : input.type === 'number' ? input.valueAsNumber : input.value;
        if (change[key] !== data.saved[key]) summary.push(labels[key] + ' → ' + change[key]);
      }
      if (change.enabled && change.managed && !change.root) {
        message.textContent = 'Enter a private directory to enable managed storage.';
        inputs.root.focus();
      } else if (!change.managed && (change.writes || change.catalog)) {
        message.textContent = 'Enable Q managed read before granting write or create/drop access.';
        inputs.managed.focus();
      } else if (summary.length) submit(change, 'Entire SQL service');
    };
    if (data.operations.length) {
      const recent = element(admin, 'details');
      element(recent, 'summary', 'Recent operations');
      for (const op of data.operations) {
        const item = element(recent,'p',op.id+' · '+op.state+(op.discarded ? ' · affected work discarded' : ''));
        if (op.validationAvailable)
          element(item,'a',' View validation').href = '/sql-schema?job='+encodeURIComponent(op.id);
      }
    }
  }

  async function load() {
    if (loading || (toggle && !toggle.checked)) return;
    loading = true;
    admin?.replaceChildren();
    actions?.replaceChildren();
    details?.replaceChildren();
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
          let config;
          if (admin && data.compiled && ['running', 'unconfigured'].includes(data.state)) {
            config = await settings();
            if (data.revision !== undefined && config.saved.revision !== data.revision) throw new Error();
            controls(config, data);
          }
          if (data.state === 'running') list(data, config);
          return;
        }
        await new Promise(resolve => setTimeout(resolve, 200));
      }
    } catch {
      status.textContent = 'Could not read database status. Refresh to try again.';
    } finally {
      loading = false;
    }
  }

  toggle?.addEventListener('change', load);
  window.addEventListener('pageshow', event => {
    if (event.persisted && admin) location.reload();
    else load();
  });
})();
