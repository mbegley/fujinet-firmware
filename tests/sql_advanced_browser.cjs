const {chromium} = require('playwright');
const assert = require('node:assert/strict');
(async () => {
  const [port,mode,path] = process.argv.slice(2);
  const browser = await chromium.launch({headless:true});
  try {
    const page = await browser.newPage({viewport:{width:1160,height:900}});
    page.setDefaultTimeout(7000);
    const errors=[];
    page.on('pageerror', e=>errors.push(e.message));
    const url='http://127.0.0.1:'+port;
    const button=name=>page.getByRole('button',{name,exact:true});
    const capture=async name=>{
      if (process.env.SQL_SCREENSHOTS) await page.screenshot({path:name+'.png',fullPage:true});
    };
    await page.goto(url+'/sql-admin');
    await page.getByText(/Saved settings/).first().waitFor();
    const setup=button('Configure Database Storage');
    if (mode==='storage') {
      await setup.waitFor();
      await capture('setup');
      await page.setViewportSize({width:390,height:844});
      await setup.focus();
      await page.keyboard.press('Enter');
      const root=page.locator('#sql-root');
      assert(await root.evaluate(n=>n===document.activeElement));
      await root.fill(path);
      await page.locator('label[for=service-Yes]').click();
      await page.getByLabel('Q managed read').check();
      await button('Save settings').click();
      await page.getByText(/chmod 700/).waitFor();
      assert.equal(await root.inputValue(),path);
      assert.equal(await root.getAttribute('aria-invalid'),'true');
      await capture('permissions-mobile');
      await root.fill(path+'-private');
      await button('Save settings').click();
      await page.getByText(/Restart required/).waitFor();
      await capture('restart');
      await page.reload();
      await page.getByText(/Restart required/).waitFor();
    } else {
      assert.equal(await setup.count(),0);
      await page.getByRole('link',{name:'orchard'}).click();
      await page.getByRole('link',{name:mode,exact:true}).click();
      await button('Edit definition').click();
      const editor=page.locator('#editor');
      await editor.getByLabel('Affinity').last().selectOption('INTEGER');
      await editor.getByLabel('Not null').last().check();
      await capture('draft-'+mode);
      await button('Validate changes').click();
      if (mode==='invalid') {
        await page.getByText(/more records omitted/).waitFor();
        assert.equal(await page.locator('#review img').count(),0);
        assert.equal(await button('Apply change').count(),0);
        await capture('diagnostics');
        await page.setViewportSize({width:390,height:844});
        await capture('diagnostics-mobile');
        assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth));
        await page.goto(url+'/sql-admin');
        await page.getByText('Recent operations',{exact:true}).click();
        await page.getByRole('link',{name:'View validation'}).last().click();
        await page.getByText(/more records omitted/).waitFor();
        await capture('reconnected');
      } else {
        await page.getByLabel('Type '+mode+' to confirm').fill(mode);
        await capture('validated');
        await page.setViewportSize({width:390,height:844});
        await page.getByText(/Preview window ended/).waitFor({timeout:35000});
        assert(await button('Apply change').isDisabled());
        await capture('expired');
        await button('Revalidate').click();
        const confirm=page.getByLabel('Type '+mode+' to confirm');
        assert.equal(await confirm.inputValue(),'');
        await confirm.fill(mode);
        await button('Apply change').click();
        await page.getByText('Change complete.').waitFor();
        await page.reload();
        await button('Edit definition').waitFor();
        await capture('modified');
      }
    }
    assert.deepEqual(errors,[]);
    console.log(mode,'passed');
  } finally {await browser.close()}
})().catch(e=>{console.error(e);process.exitCode=1});
