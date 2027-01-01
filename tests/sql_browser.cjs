const { chromium } = require('playwright');
const assert = require('node:assert/strict');
(async () => {
  const browser = await chromium.launch({headless:true});
  try {
    const page = await browser.newPage({viewport:{width:1200,height:900}});
    const errors = [], codes = [];
    page.on('pageerror', e => errors.push(e.stack.slice(0,400)));
    page.on('console', m => {if (m.type()==='error') errors.push(m.text().slice(0,150))});
    page.on('response',r => {if (r.url().endsWith('/api/v1/sql')) codes.push(r.status())});
    const port = Number(process.argv[2]), mode = process.argv[3];
    assert(Number.isInteger(port) && port > 0 && port < 65536);
    const url = 'http://127.0.0.1:'+port+'/';
    await page.goto(url);
    const panel = page.locator('#sql-databases');
    assert.equal(await panel.count(),1);
    assert.equal(await panel.isVisible(),false);
    await page.locator('#experimental').evaluate(el => el.click());
    await panel.waitFor();
    await page.waitForFunction(() => /Yes|disabled in|No service/.test(document.querySelector('#sql-databases [role=status]').textContent));
    assert(await page.locator('#sql-warning').isVisible());
    if (mode === 'on') {
      assert.equal(await panel.locator('.settings-header .logowob').count(), 1);
      assert.equal(await panel.locator('.settings-left .svgicon svg').count(), 1);
      assert.equal(await panel.locator('thead th').count(), 4);
      assert.equal(await panel.locator('input').count(), 0);
      assert.equal(await panel.locator('tbody tr').count(),2);
      assert((await panel.innerText()).includes('orchard'));
    } else if (mode === 'off') {
      assert((await panel.innerText()).includes('disabled in'));
      assert(await panel.getByText('Manage').isHidden());
    }
    async function capture(name, home=false) {
      if (!process.env.SQL_SCREENSHOTS) return;
      if (home) await panel.evaluate(node => node.scrollIntoView({block:'center'}));
      await page.screenshot({path:name+'.png', fullPage:!home});
    }
    await capture(mode+'-home',true);
    await page.setViewportSize({width:390,height:844});
    await capture(mode+'-narrow',true);
    if (mode !== 'off') {
      await panel.getByRole('button', {name:'Manage'}).click();
      await page.waitForURL(url+'sql-admin');
      await panel.getByText('Saved settings · revision 0').waitFor();
      assert.equal(await panel.locator('.radio-container .r-yes-no').count(),2);
      assert.equal(await panel.getByLabel('CSV file').count(), mode === 'on' ? 1 : 0);
      await capture(mode+'-admin-mobile');
      await page.setViewportSize({width:1200,height:900});
      await capture(mode+'-admin');
      if (mode === 'empty') assert(await panel.getByText('Create Database').isDisabled());
    }
    if (mode === 'on') {
      const password = require('node:crypto').randomBytes(10).toString('hex');
      const client = page.context().request;
      const set = await client.post(url+'password', {form:{current:'',new:password,confirm:password}});
      assert((await set.json()).password_set);
      const login = await client.post(url+'login', {form:{password,next:'/'},maxRedirects:0});
      assert.equal(login.status(),303);
      await page.reload();
      await panel.waitFor();
      await panel.locator('tbody tr').first().waitFor();
      assert(await page.locator('#sql-warning').isHidden());
      const policies = panel.locator('tbody select');
      await policies.selectOption('read');
      await panel.getByRole('button', {name: 'Apply policy'}).click();
      await page.waitForFunction(() => document.querySelector('#sql-message').textContent.includes('complete'));
      await panel.getByText('Saved settings · revision 1').waitFor();
      assert.equal(await policies.inputValue(), 'read');
      await panel.locator('input[type=number]').first().fill('123');
      await panel.getByRole('button', {name: 'Save settings'}).click();
      await panel.getByText('Saved settings · revision 2').waitFor();
      await page.reload();
      await panel.getByText('Saved settings · revision 2').waitFor();
      assert.equal(await panel.locator('input[type=number]').first().inputValue(), '123');
      await capture('authenticated');
      const create = panel.getByLabel('New database');
      await create.fill('orchard');
      await panel.getByRole('button', {name:'Create Database'}).click();
      await panel.getByText(/Check the name/).waitFor();
      await panel.getByText('Saved settings · revision 2').waitFor();
      await capture('collision');
      await create.fill('temporary');
      await panel.getByRole('button', {name:'Create Database'}).click();
      await panel.getByText('Saved settings · revision 3').waitFor();
      await panel.getByRole('link',{name:'temporary'}).click();
      await panel.getByText('No tables yet.').waitFor();
      await capture('schema-empty');
      const click = name => panel.getByRole('button',{name,exact:true}).click();
      const fill = (label,value) => panel.getByLabel(label,{exact:true}).fill(value);
      await click('Create Table');
      await fill('Table name','Items');
      await fill('Column name','id');
      await click('Add primary key column');
      await fill('primary key column 1','id');
      await click('Add another column');
      await panel.getByLabel('Column name').last().fill('value');
      await panel.getByLabel('Affinity').last().selectOption('TEXT');
      await click('Preview SQL');
      await panel.locator('#review pre').waitFor();
      assert((await panel.locator('#review pre').innerText()).includes('PRIMARY KEY ("id")'));
      await capture('schema-preview');
      await click('Apply change');
      await panel.getByText('Change complete.').waitFor();
      await panel.getByText('Add column',{exact:true}).waitFor();
      await capture('schema-table');
      await page.setViewportSize({width:390,height:844});
      await capture('schema-mobile');
      assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth));
      await page.setViewportSize({width:1200,height:900});
      await click('Add column');
      await fill('Column name','rank');
      await click('Preview SQL');
      await click('Apply change');
      await panel.getByRole('cell',{name:'rank'}).waitFor();
      await click('Create index');
      await fill('Index name','by rank');
      await panel.getByLabel('Indexed column').selectOption('rank');
      await click('Preview SQL');
      await click('Apply change');
      await panel.getByText(/Index by rank/).waitFor();
      await click('Drop index');
      await click('Preview SQL');
      await fill('Type by rank to confirm','by rank');
      await click('Apply change');
      await page.waitForFunction(()=>!document.body.innerText.includes('Index by rank') &&
        document.body.innerText.includes('Change complete.'));
      await panel.getByText('All tables').click();
      await panel.getByRole('link',{name:'Items'}).waitFor();
      await capture('schema-detail');
      await page.reload();
      await panel.getByRole('link',{name:'Items'}).waitFor();
      await panel.getByText('Back to SQL Administration').click();
      await panel.getByText('Saved settings · revision 3').waitFor();
      page.once('dialog', dialog => dialog.accept('renamed'));
      await panel.locator('tr').filter({hasText:'temporary'}).getByText('Rename').click();
      await panel.getByText('Saved settings · revision 4').waitFor();
      page.once('dialog', dialog => dialog.accept('renamed'));
      await panel.locator('tr').filter({has:page.getByRole('cell',{name:'renamed',exact:true})}).getByText('Drop').click();
      await panel.getByText('Saved settings · revision 5').waitFor();
      await page.reload();
      await panel.getByText('Saved settings · revision 5').waitFor();
      await panel.getByText('Back to FujiNet').click();
      await page.waitForURL(url);
      if (!await page.locator('#experimental').isChecked())
        await page.locator('#experimental').evaluate(el => el.click());
      await page.locator('#password_current').fill(password);
      page.once('dialog', dialog => dialog.accept());
      await page.locator('#password-remove').click();
      await page.locator('#sql-warning').waitFor();
      assert((await page.locator('#password-status').innerText()).includes('removed'));
    }
    console.log(mode, codes, errors);
    assert(codes.includes(200));
    assert.deepEqual(errors,[]);
  } finally { await browser.close(); }
})().catch(e => {console.error(e);process.exitCode=1})
