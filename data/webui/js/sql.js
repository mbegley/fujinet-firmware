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

  async function load() {
    if (refresh.disabled || !toggle.checked) return;
    refresh.disabled = true;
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
