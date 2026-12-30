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
    await page.waitForFunction(() => /running|disabled in|No service/.test(document.querySelector('#sql-databases [role=status]').textContent));
    assert(await page.locator('#sql-warning').isVisible());
    if (mode === 'on') {
      await panel.locator('#sql-admin select').waitFor();
      assert.equal(await panel.locator('tbody tr').count(),2);
      assert((await panel.innerText()).includes('orchard'));
    } else assert((await panel.innerText()).includes('disabled in'));
    if (process.env.SQL_SCREENSHOTS) await panel.screenshot({path:mode+'.png'});
    await panel.getByRole('button', {name: 'Refresh status'}).click();
    await page.waitForFunction(() => !document.querySelector('#sql-databases button').disabled);
    if (mode === 'on') {
      const password = require('node:crypto').randomBytes(10).toString('hex');
      const client = page.context().request;
      const set = await client.post(url+'password', {form:{current:'',new:password,confirm:password}});
      assert((await set.json()).password_set);
      const login = await client.post(url+'login', {form:{password,next:'/'},maxRedirects:0});
      assert.equal(login.status(),303);
      await page.reload();
      if (!await page.locator('#experimental').isChecked())
        await page.locator('#experimental').evaluate(el => el.click());
      await panel.waitFor();
      await panel.locator('tbody tr').first().waitFor();
      assert(await page.locator('#sql-warning').isHidden());
      const policies = panel.locator('#sql-admin select');
      await policies.selectOption('read');
      await panel.getByRole('button', {name: 'Apply policy'}).click();
      await page.waitForFunction(() => document.querySelector('#sql-message').textContent.includes('complete'));
      await panel.getByText('Saved settings · revision 1').waitFor();
      assert.equal(await policies.inputValue(), 'read');
      await panel.locator('input[type=number]').first().fill('123');
      await panel.getByRole('button', {name: 'Save settings'}).click();
      await panel.getByText('Saved settings · revision 2').waitFor();
      await page.reload();
      if (!await page.locator('#experimental').isChecked())
        await page.locator('#experimental').evaluate(el => el.click());
      await panel.getByText('Saved settings · revision 2').waitFor();
      assert.equal(await panel.locator('input[type=number]').first().inputValue(), '123');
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
