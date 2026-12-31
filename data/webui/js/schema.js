(() => {
  'use strict';
  const endpoint = '/api/v1/sql/schema';
  const query = new URLSearchParams(location.search);
  const name = query.get('db');
  const selected = query.get('table');
  const detail = document.getElementById('detail');
  const editor = document.getElementById('editor');
  const review = document.getElementById('review');
  const feedback = document.getElementById('feedback');
  let target, schema;
  const problems = {
    stale: 'The database, settings or preview changed. Refresh and review again.',
    unavailable: 'Database unavailable. Check the private catalog, locks and service status.',
    unsupported: 'Dependencies prevent this direct change. Check keys, indexes, views and triggers.',
    invalid: 'Invalid definition. Check names, defaults and constraints.',
    unresolved: 'Resolve the outstanding application receipt first.',
    limit: 'This operation exceeds the direct schema limits.',
    failed: 'Change failed. Check constraints, storage and locks.',
    uncertain: 'Outcome uncertain. Stop writes and verify the database independently.',
    expired: 'The request expired before execution.'
  };

  function node(parent, tag, text = '') {
    const n = document.createElement(tag);
    n.textContent = text;
    parent.append(n);
    return n;
  }

  function link(parent, table) {
    const params = new URLSearchParams({db:name});
    if (table) params.set('table', table);
    node(parent, 'a', table || 'All tables').href = '/sql-schema?' + params;
  }

  function button(parent, label, fn) {
    const b = node(parent, 'button', label);
    b.type = 'button';
    b.onclick = async () => {
      b.disabled = true;
      try { await fn(); }
      catch (error) { feedback.textContent = error.message; feedback.scrollIntoView({block:'center'}); }
      finally { b.disabled = false; }
    };
    return b;
  }

  function field(parent, title, values) {
    const label = node(parent, 'label', title);
    const input = node(label, Array.isArray(values) ? 'select' : 'input');
    if (Array.isArray(values)) {
      for (const option of values) node(input, 'option', option).value = option;
    } else {
      input.type = values || 'text';
      input.maxLength = 64;
    }
    return input;
  }

  async function read(url) {
    for (let i = 0; i < 60; ++i) {
      const res = await fetch(url, {cache:'no-store',mode:'same-origin'});
      if (res.status === 200) return res.json();
      if (res.status !== 202) throw Error('Service unavailable. Reload to verify your session.');
      await new Promise(resolve => setTimeout(resolve, 150));
    }
    throw Error('Outcome unknown. Check Recent operations before retrying.');
  }

  async function request(data) {
    const id = Array.from(crypto.getRandomValues(new Uint8Array(12)), x => x.toString(16).padStart(2,'0')).join('');
    const body = JSON.stringify({...target,...data,id});
    if (new TextEncoder().encode(body).length > 2048) throw Error('Definition exceeds the 2048-byte request limit.');
    feedback.textContent = 'Checking ' + name + '…';
    const res = await fetch(endpoint, {method:'POST', mode:'same-origin', cache:'no-store', body,
      headers:{'Content-Type':'application/json','X-FujiNet-SQL':'1'}});
    if (!res.ok) throw Error(res.status === 400 ? problems.invalid : 'Request rejected. Verify session or worker availability.');
    const result = await read(endpoint+'/'+id);
    if (problems[result.state]) throw Error(problems[result.state] +
      (result.discarded ? ' Affected work was already discarded.' : ''));
    return result;
  }

  async function apply(body) {
    review.replaceChildren();
    const result = await request(body);
    if (result.state === 'conflict') {
      feedback.textContent = 'Change paused. Review affected work.';
      node(review,'h3','Conflict on ' + name + ' · ' + body.operation.table);
      node(review,'p',result.connections + ' connections, ' + result.dirty + ' dirty results, ' +
        result.transactions + ' transactions, ' + result.uploads + ' uploads, ' + result.receipts + ' unresolved outcomes.');
      node(review,'p','Force discards affected edits and uploads and rolls back transactions, even if a later step fails.');
      if (result.confirmation && !body.confirmation) {
        button(review,'Force and discard',() => {
          if (confirm('Discard affected work on ' + name + ' and apply the reviewed change?'))
            return apply({...body,confirmation:result.confirmation});
        });
      } else node(review,'p','Activity changed. Preview again.');
      review.scrollIntoView({block:'center'});
      return;
    }
    if (result.state !== 'complete') throw Error('Verify the operation before continuing.');
    const op = body.operation;
    if (op.kind === 'renameTable') query.set('table',op.name);
    if (op.kind === 'createTable') query.set('table',op.table);
    if (op.kind === 'dropTable') query.delete('table');
    query.set('done', result.id);
    location.replace('/sql-schema?' + query);
  }

  async function preview(operation) {
    review.replaceChildren();
    const draft = {action:'preview',version:schema.version,operation,ticket:'',confirm:'',confirmation:''};
    const result = await request(draft);
    if (result.state !== 'preview') throw Error('Preview unavailable.');
    feedback.textContent = 'Review the generated statement.';
    node(review,'h3','SQL preview · ' + name);
    node(review,'pre',result.sql);
    node(review,'p','Valid for 30 seconds. Existing results may require a fresh query before saving.');
    const destructive = operation.kind.startsWith('drop');
    const expected = operation.name || operation.table;
    let typed;
    if (destructive) {
      node(review,'strong','Permanent removal with no backup. Dropping a unique index removes its uniqueness rule.');
      typed = field(review,'Type ' + expected + ' to confirm');
    }
    button(review,'Apply change',() => {
      if (typed && typed.value !== expected) throw Error('Type the exact name shown in the preview.');
      return apply({...draft,action:'apply',ticket:result.ticket,confirm:typed ? typed.value : ''});
    });
    button(review,'Cancel',() => review.replaceChildren());
    review.scrollIntoView({block:'center'});
  }

  function column(parent) {
    const group = node(parent,'fieldset');
    node(group,'legend','Column');
    const col = field(group,'Column name');
    const type = field(group,'Affinity',['INTEGER','REAL','TEXT','BLOB','NUMERIC']);
    const required = field(group,'Not null','checkbox');
    const kind = field(group,'Default',['None','NULL','INTEGER','REAL','TEXT']);
    const value = field(group,'Default value');
    const op = field(group,'Check',['None','=','<>','<','<=','>','>=']);
    const testType = field(group,'Compare as',['INTEGER','REAL','TEXT']);
    const test = field(group,'Compare with');
    return () => ({name:col.value,type:type.value,required:required.checked,
      default:kind.value==='None' ? null : {type:kind.value,value:kind.value==='NULL'?'':value.value},
      check:op.value==='None' ? null : {op:op.value,value:{type:testType.value,value:test.value}}});
  }

  function keys(parent, title) {
    const inputs = node(parent,'div');
    const list = [];
    const add = button(parent,'Add ' + title,() => {
      list.push(field(inputs,title + ' ' + (list.length+1)));
      if (list.length===8) add.hidden = true;
    });
    return () => list.map(input => input.value).filter(Boolean);
  }

  function createTable() {
    editor.replaceChildren();
    review.replaceChildren();
    node(editor,'h3','Create table');
    node(editor,'p','SQLite types specify affinity. Enter key columns in order, using exact names. Leave optional keys empty to omit them.');
    const table = field(editor,'Table name');
    const definitions = node(editor,'div');
    const columns = [column(definitions)];
    button(editor,'Add another column',() => {
      if (columns.length<16) columns.push(column(definitions));
      review.replaceChildren();
    });
    const primary = keys(editor,'primary key column');
    const unique = keys(editor,'unique key column');
    const references = node(editor,'details');
    node(references,'summary','Foreign key');
    const parent = field(references,'Parent table');
    const local = keys(references,'local column');
    const remote = keys(references,'parent column');
    const actions = ['NO ACTION','RESTRICT'];
    const del = field(references,'On delete',actions);
    const update = field(references,'On update',actions);
    button(editor,'Preview SQL',() => preview({kind:'createTable',table:table.value,
      columns:columns.map(get => get()),primary:primary(),unique:unique(),
      foreign:parent.value || local().length || remote().length ?
        {table:parent.value,local:local(),remote:remote(),delete:del.value,update:update.value}:null}));
    table.focus();
  }

  function modify(table, fields, indexes) {
    const choices = {addColumn:'Add column',renameColumn:'Rename column',dropColumn:'Drop column',
      createIndex:'Create index',dropIndex:'Drop index',renameTable:'Rename table',dropTable:'Drop table'};
    const bar = node(detail,'div');
    for (const [kind,title] of Object.entries(choices)) {
      const start = button(bar,title,() => {
        editor.replaceChildren();
        review.replaceChildren();
        node(editor,'h3',title + ' · ' + table);
        const readFields = [];
        const input = (key,label,options) => {
          const n = field(editor,label,options);
          readFields.push(op => {op[key] = n.type==='checkbox' ? n.checked : n.value;});
        };
        if (kind==='addColumn') {
          const get = column(editor);
          readFields.push(op => {op.column=get();});
        } else if (kind==='createIndex') {
          input('name','Index name');
          input('unique','Unique','checkbox');
          const list = node(editor,'div');
          const columns = [];
          function add() {
            if (columns.length===8) return;
            review.replaceChildren();
            const col = field(list,'Indexed column',fields);
            const direction = field(list,'Direction',['ASC','DESC']);
            columns.push(() => ({name:col.value,direction:direction.value}));
          }
          add();
          button(editor,'Add index column',add);
          readFields.push(op => {op.columns=columns.map(get => get());});
        } else if (kind==='dropIndex') input('name','Index',indexes);
        else if (kind==='renameTable') input('name','New table name');
        else if (kind!=='dropTable') {
          input('name','Column',fields);
          if (kind==='renameColumn') input('destination','New column name');
        }
        button(editor,'Preview SQL',() => {
          const op = {kind,table};
          readFields.forEach(read => read(op));
          return preview(op);
        });
        editor.scrollIntoView({block:'nearest'});
      });
      if (kind==='dropIndex' && !indexes.length) start.disabled=true;
    }
  }

  function grid(headers, rows) {
    const table = node(detail,'table');
    for (const label of headers) node(table.createTHead().rows[0] || table.tHead.insertRow(),'th',label);
    const body = table.createTBody();
    for (const values of rows) {
      const row = body.insertRow();
      for (const value of values) {
        const cell = row.insertCell();
        if (typeof value === 'function') value(cell);
        else cell.textContent = value;
      }
    }
  }

  async function load() {
    const [summary, admin] = await Promise.all([read('/api/v1/sql'), read('/api/v1/sql/admin')]);
    const db = summary.databases?.find(item => item.kind==='managed' && item.name===name);
    const policy = admin.policies?.find(p => p.name===name);
    if (!db || !policy || !admin.lifecycle) throw Error(problems.unavailable);
    target = {name,identity:policy.identity,revision:admin.saved.revision};
    schema = (await request({action:'inspect'})).schema;
    if (!schema) throw Error(problems.unavailable);
    const recent = admin.operations.find(op => op.id===query.get('done'));
    feedback.textContent = recent?.state==='complete' ? 'Change complete.' : '';
    node(detail,'h2',name);
    node(detail,'p',(db.bytes?.toLocaleString() ?? 'Unknown') + ' bytes · ' + (db.tables ?? 'Unknown') +
      (db.tables===1?' table':' tables') + ' · Local policy ' + policy.access + ' · Effective ' + db.access + ' · Schema ' + schema.version);
    const unsupported = !schema.columns || schema.tables.some(t=>t[1]!=='table') ||
      schema.objects.some(o=>['trigger','view'].includes(o[0])) ||
      schema.columns.some(c=>c[6]) || schema.indexes.some(i=>i[4] || i[5]===null);
    const writable = !unsupported && db.bytes!=null && db.bytes<=1048576;
    if (!writable) node(detail,'p','Inspection only. Unsupported dependencies, virtual schema or size above 1 MiB.');
    if (!selected) {
      if (!schema.tables.length) node(detail,'p','No tables yet.');
      else grid(['Table','Type','Columns','Primary key','Indexes'],schema.tables.map(([table,type,count,wr,strict]) => {
        const pk = schema.columns?.filter(c => c[0]===table && c[5]).sort((a,b)=>a[5]-b[5]).map(c=>c[1]);
        return [cell=>link(cell,table),type+(wr?' · WITHOUT ROWID':'')+(strict?' · STRICT':''),count,
          pk ? pk.join(', ') || '—' : 'Unknown',schema.indexes ? new Set(schema.indexes.filter(i=>i[0]===table).map(i=>i[1])).size:'Unknown'];
      }));
      if (writable) button(detail,'Create Table',createTable);
      return;
    }
    link(detail,null);
    if (!schema.tables.some(t=>t[0]===selected)) throw Error('This table is no longer listed.');
    node(detail,'h3',selected);
    const columns = schema.columns?.filter(c=>c[0]===selected) || [];
    if (columns.length) grid(['Column','Type','Not null','Default','PK order'],columns.map(c=>
      [c[1]+(c[6]?' (hidden or generated)':''),c[2]||'—',c[3]?'Yes':'No',c[4]??'—',c[5]||'—']));
    else node(detail,'p','Column details unavailable. See stored definition.');
    const indexes = schema.indexes?.filter(i=>i[0]===selected) || [];
    for (const [,index,unique,origin,partial,col,desc,coll] of indexes)
      node(detail,'p',(unique?'Unique ':'')+'Index '+index+' ('+origin+') · '+(col??'expression')+
        (desc?' DESC':' ASC')+' · '+coll+(partial?' · partial':''));
    for (const [,id,seq,from,parent,to,update,del] of schema.foreignKeys?.filter(f=>f[0]===selected) || [])
      node(detail,'p','Foreign key '+id+'.'+(seq+1)+' · '+from+' → '+parent+'.'+(to??'primary key')+' · Update '+update+' · Delete '+del);
    for (const [,title,owner,sql] of schema.objects)
      if (owner===selected) node(detail,'pre',sql || title);
    node(detail,'p','Changing existing column types, defaults and constraints requires a table rebuild and is unavailable.');
    if (writable) modify(selected,columns.map(c=>c[1]),[...new Set(indexes.filter(i=>i[3]==='c').map(i=>i[1]))]);
  }

  editor.oninput = () => review.replaceChildren();
  window.addEventListener('pageshow',event => { if (event.persisted) location.reload(); });
  load().catch(error => { feedback.textContent = error.message; });
})();
