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
    limit: 'A storage, row, or work limit stopped the operation. No schema change committed.',
    cancelled: 'Job cancelled. No schema change committed.',
    constraint: 'Validation failed. No schema change committed. Correct the data or definition before retrying.',
    failed: 'Change failed. Check constraints, storage and locks.',
    uncertain: 'Outcome uncertain. Stop writes and verify the database independently.',
    expired: 'The request expired before execution.'
  };

  function problem(result) {
    if (result.state !== 'limit') return problems[result.state];
    const limits = {
      indexedRows:'An explicit index or proposed UNIQUE constraint limits this rebuild to 512 rows.',
      rows:'This rebuild exceeds 4096 rows.',
      rowBytes:'A row exceeds 4096 logical bytes including rowid.',
      instructions:'The SQLite instruction budget was reached.',
      deadline:'The ten-second job deadline expired.',
      slice:'A worker step exceeded 25 ms. Check storage latency and load.',
      space:'Storage or the SQLite page allowance was exhausted. Check free space.',
      length:'A value or statement exceeded the SQLite length limit.'
    };
    return limits[result.reason] ? limits[result.reason] + ' No schema change committed. Review the definition and storage before retrying.' : problems.limit;
  }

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
    for (let i = 0; i < 110; ++i) {
      const res = await fetch(url, {cache:'no-store',mode:'same-origin'});
      if (res.status === 200) return res.json();
      if (res.status !== 202) throw Error('Service unavailable. Reload to verify your session.');
      const pending = await res.json();
      if (pending.phase) progress(pending);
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
    if (data.operation?.kind==='rebuild') {
      query.set('job',id);
      history.replaceState(null,'','/sql-schema?'+query);
    }
    const result = await read(endpoint+'/'+id);
    if (query.get('job')===id) {
      query.delete('job');
      history.replaceState(null,'','/sql-schema?'+query);
    }
    if (result.validation) report(result);
    if (data.action==='inspect' && result.state==='limit')
      throw Error('Cannot display the complete schema. Inspection allows up to 64 tables or views, 1024 columns, 64 KiB of metadata and an 8 MiB database. Object counts and processing time are also limited.');
    if (problem(result)) throw Error(problem(result) +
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
    const revision = draftRevision;
    const rebuildDraft = operation.kind==='rebuild';
    const started = performance.now();
    const result = await request(draft);
    if (rebuildDraft && revision !== draftRevision) {
      review.replaceChildren();
      throw Error('Draft changed during validation. Validate the updated definition.');
    }
    if (result.state !== 'preview') throw Error('Preview unavailable.');
    feedback.textContent = 'Review the generated statement.';
    node(review,'h3','SQL preview · ' + name);
    node(review,'pre',result.sql);
    const expiry = node(review,'p','Preview valid for up to 30 seconds. Existing results may require a fresh query before saving.');
    const rebuild = operation.kind==='rebuild';
    if (rebuild) {
      node(review,'p','The worker will copy and verify each row, replace the table, restore supported indexes and check integrity. Validation is preliminary. Data can change before Apply.');
      node(review,'h4','Current definition');
      node(review,'pre',schema.objects.find(o=>o[0]==='table' && o[1]===operation.table)[3]);
    }
    const destructive = rebuild || operation.kind.startsWith('drop');
    const expected = operation.name || operation.table;
    let typed;
    if (destructive) {
      node(review,'strong',rebuild ? 'Confirm the replacement of this table.' : 'Permanent removal with no backup. Dropping a unique index removes its uniqueness rule.');
      typed = field(review,'Type ' + expected + ' to confirm');
    }
    const applyButton = button(review,'Apply change',() => {
      if (typed && typed.value !== expected) throw Error('Type the exact name shown in the preview.');
      return apply({...draft,action:'apply',ticket:result.ticket,confirm:typed ? typed.value : ''});
    });
    if (rebuild) {
      button(review,'Revalidate',() => preview(operation));
      setTimeout(() => {
        if (!expiry.isConnected) return;
        applyButton.disabled = true;
        expiry.textContent = 'Preview window ended. Revalidate, then confirm the table name again.';
      }, Math.max(0,30000-(performance.now()-started)));
    }
    button(review,'Cancel',() => review.replaceChildren());
    review.scrollIntoView({block:'center'});
  }

  function literal(value) {
    if (value===null) return null;
    if (value==="NULL") return {type:"NULL",value:""};
    if (value.startsWith("'") && value.endsWith("'"))
      return {type:"TEXT",value:value.slice(1,-1).replaceAll("''","'")};
    return {type:value.includes('.')?'REAL':'INTEGER',value};
  }

  // Only offer a draft for a fully recognized definition. The server regenerates both sides.
  function original(table, fields, indexes) {
    if (!fields.length || fields.length>8 || schema.foreignKeys.some(f=>f[0]===table || f[4]===table)) return;
    const quote = s => '"' + s.replaceAll('"','""') + '"';
    let ddl = schema.objects.find(o=>o[0]==='table' && o[1]===table)?.[3] || '';
    function take(prefix) {
      if (!ddl.startsWith(prefix)) return false;
      ddl = ddl.slice(prefix.length);
      return true;
    }
    if (!take('CREATE TABLE '+quote(table)+' (')) return;
    const columns = [], primary = [], unique = indexes.filter(i=>i[3]==='u').map(i=>i[5]);
    for (const [,name,type,required,value,pk] of fields) {
      if (columns.length && !take(', ')) return;
      if (!['INTEGER','REAL','TEXT','BLOB','NUMERIC'].includes(type) ||
          !take(quote(name)+' '+type) || (required && !take(' NOT NULL')) ||
          (value!==null && !take(' DEFAULT '+value))) return;
      let check = null;
      if (take(' CHECK ('+quote(name)+' ')) {
        const op = ['<>','<=','>=','=','<','>'].find(o=>take(o+' '));
        if (!op) return;
        let end = 0;
        if (ddl[0]==="'") {
          end++;
          while (end<ddl.length) {
            if (ddl[end++]==="'") {
              if (ddl[end]!=="'") break;
              end++;
            }
          }
        } else end=ddl.indexOf(')');
        if (end<=0) return;
        check = {op,value:literal(ddl.slice(0,end))};
        ddl=ddl.slice(end);
        if (!take(')')) return;
      }
      if (pk) primary.push(name);
      columns.push({name,type,required:!!required,default:literal(value),check});
    }
    if (primary.length && (primary.length!==1 || !take(', PRIMARY KEY ('+quote(primary[0])+')'))) return;
    if (unique.length && !take(', UNIQUE ('+unique.map(quote).join(', ')+')')) return;
    if (ddl!==')') return;
    return {kind:'createTable',table,columns,primary,unique,foreign:null};
  }

  function editDefinition(before) {
    editor.replaceChildren();
    review.replaceChildren();
    node(editor,'h3','Edit definition · '+before.table);
    node(editor,'p','Validate all rows before applying one atomic change. Defaults affect future inserts only. A new integer primary key must match every existing rowid.');
    node(editor,'p','WebUI rebuild only · 4096 rows, or 512 with an explicit index or proposed UNIQUE key. Ordinary SQL indexes have no such row cap. The whole database must fit in 256 KiB.');
    node(editor,'p','Conversions must be exact. For example, text 07 cannot become integer 7 without losing the leading zero.');
    const columns = before.columns.map(c=>column(editor,c));
    const primary = field(editor,'Integer primary key',['',...before.columns.map(c=>c.name)]);
    primary.value=before.primary[0] || '';
    const unique = keys(editor,'unique key column',before.unique);
    button(editor,'Validate changes',() => {
      const after = {...before,columns:columns.map(get=>get()),primary:primary.value?[primary.value]:[],unique:unique()};
      if (JSON.stringify(before)===JSON.stringify(after)) throw Error('Change a field before validating.');
      return preview({kind:'rebuild',table:before.table,before,after});
    });
    editor.scrollIntoView({block:'start'});
  }

  function report(result) {
    const v = result.validation;
    if (!v) return;
    const summary = node(review,'div');
    node(summary,'p',(v.complete?'Scan complete':'Scan incomplete')+' · '+v.examined+' examined · '+
      (v.examined-v.invalid)+' compatible · '+v.invalid+' incompatible');
    node(summary,'p','Whole database '+v.source+' bytes · 1 MiB page limit each for the database and temporary validation store. At least 8 MiB free required. Journal size varies.');
    node(summary,'p',result.connections+' connections · '+result.dirty+' dirty results · '+result.transactions+
      ' transactions · '+result.uploads+' uploads · '+result.receipts+' unresolved writes');
    const causes = {conversion:'No exact conversion',required:'NULL in required column',rowid:'Key would change rowid',
      unique:'Duplicate key',check:'CHECK failed',affinity:'SQLite changed the type or value',constraint:'Constraint failed'};
    for (const [reason,count] of Object.entries(v.counts))
      node(summary,'p',(causes[reason] || reason)+' · '+count);
    for (const f of v.failures)
      node(summary,'p','Rowid '+f.key+' · '+f.column+' · '+(causes[f.reason] || f.reason)+' · '+f.value);
    if (v.invalid>v.failures.length) node(summary,'p',(v.invalid-v.failures.length)+' more records omitted.');
  }

  function progress(active) {
    feedback.replaceChildren();
    node(feedback,'span',active.phase+' · '+active.rows+' rows · '+active.bytes+' bytes · '+active.id+' ');
    if (active.phase!=='committing') button(feedback,'Cancel job',async () => {
      const res = await fetch(endpoint,{method:'POST',mode:'same-origin',cache:'no-store',
        headers:{'Content-Type':'application/json','X-FujiNet-SQL':'1'},body:JSON.stringify({action:'cancel',id:active.id})});
      feedback.textContent = res.status===202 ? 'Cancellation requested. Waiting for rollback.' :
        'Cancellation unavailable. Check the final outcome.';
    });
  }

  function column(parent, initial) {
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
    value.maxLength = test.maxLength = 128;
    if (initial) {
      group.querySelector('legend').textContent = initial.name;
      col.value = initial.name;
      col.readOnly = true;
      type.value = initial.type;
      required.checked = initial.required;
      if (initial.default) {
        kind.value = initial.default.type;
        value.value = initial.default.value;
      }
      if (initial.check) {
        op.value = initial.check.op;
        testType.value = initial.check.value.type;
        test.value = initial.check.value.value;
      }
    }
    return () => ({name:col.value,type:type.value,required:required.checked,
      default:kind.value==='None' ? null : {type:kind.value,value:kind.value==='NULL'?'':value.value},
      check:op.value==='None' ? null : {op:op.value,value:{type:testType.value,value:test.value}}});
  }

  function keys(parent, title, initial=[]) {
    const inputs = node(parent,'div');
    const list = [];
    for (const value of initial) {
      const input = field(inputs,title + ' ' + (list.length+1));
      input.value=value;
      list.push(input);
    }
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
    const job=query.get('job');
    if (job && /^[a-f0-9]{24}$/.test(job)) {
      const outcome=await read(endpoint+'/'+job);
      feedback.textContent='Job '+job+' · '+outcome.state+'. '+(problem(outcome) || 'Review the schema before continuing.');
      report(outcome);
      query.delete('job');
      if (name) link(review,null);
      return;
    }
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
    const restriction = !writable ? 'This database is inspection only.' :
      db.bytes>262144 ? 'The whole database exceeds 256 KiB.' :
      indexes.filter(i=>i[3]==='c').length>1 ? 'Only one single-column explicit index is supported.' :
      schema.foreignKeys?.some(f=>f[0]===selected || f[4].toLowerCase()===selected.toLowerCase()) ?
        'This table participates in a foreign key.' : '';
    const draft = !restriction && original(selected,columns,indexes);
    if (draft) button(detail,'Edit definition',()=>editDefinition(draft));
    else node(detail,'p','Rebuild unavailable. '+(restriction || 'Requires a recognized definition with up to eight columns and at most one primary key column.'));
    if (writable) modify(selected,columns.map(c=>c[1]),[...new Set(indexes.filter(i=>i[3]==='c').map(i=>i[1]))]);
  }

  let draftRevision = 0;
  editor.oninput = () => {
    ++draftRevision;
    review.replaceChildren();
  };
  window.addEventListener('pageshow',event => { if (event.persisted) location.reload(); });
  load().catch(error => { feedback.textContent = error.message; });
})();
