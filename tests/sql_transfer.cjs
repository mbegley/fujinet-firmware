const {chromium} = require('playwright');
const assert = require('node:assert/strict');
(async () => {
  const browser = await chromium.launch({headless:true});
  try {
    const page = await browser.newPage({viewport:{width:390,height:844}});
    const errors = [];
    page.on('pageerror', error=>errors.push(error.message));
    page.on('response', response=> { if (response.url().includes('/transfer/') && !response.ok()) console.log('transfer',response.status(),response.url()); });
    await page.goto('http://127.0.0.1:'+process.argv[2]+'/sql-admin');
    if (process.env.CSV_SESSION) {
      const value = require("node:fs").readFileSync(0,"utf8").split(";")[0].split("=")[1];
      await page.context().addCookies([{name:"fnsession",value,url:"http://127.0.0.1:"+process.argv[2]}]);
      await page.goto("http://127.0.0.1:"+process.argv[2]+"/sql-admin");
    }
    const panel = page.locator('.csv-preview');
    const button = name=>panel.getByRole('button',{name,exact:true});
    const capture = async name=>{
      if (process.env.SQL_SCREENSHOTS) await page.screenshot({path:'csv-'+name+'.png',fullPage:true});
    };
    async function upload(buffer) {
      await panel.getByLabel('CSV file').setInputFiles({name:'<b>sample.csv',mimeType:'text/csv',buffer});
      await button('Upload for preview').focus();
      await page.keyboard.press('Enter');
      await panel.locator('p[role=status]').filter({hasText:/finalized|unavailable|failed|expiry|busy|expired|reselect/i}).waitFor({timeout:180000});
      assert.match(await panel.locator('p[role=status]').innerText(),/finalized/);
      await button('Preview').click();
    }
    // Let firmware accept the first chunk and drop only its browser response.
    await page.route('**/transfer/chunk', async route=>{
      const response = await route.fetch();
      assert.equal(response.status(),202);
      await route.abort('failed');
    },{times:1});
    await upload(Buffer.from('<img src=x>,id\n<script>bad()</script>,001\n'));
    await panel.getByText('<script>bad()</script>',{exact:true}).waitFor();
    assert.equal(await panel.locator('script,img,b').count(),0);
    assert.equal(await panel.locator('th:visible').count(),2);
    assert(await page.evaluate(()=>document.documentElement.scrollWidth<=innerWidth));
    await capture('preview');
    await panel.getByLabel('First row').uncheck();
    await button('Repreview').click();
    await panel.getByText('2 data rows scanned',{exact:false}).waitFor();
    await button('Cancel / release').click();
    await panel.getByText(/Released/).waitFor();
    await upload(Buffer.from('a,b\n'+'1,2\n'.repeat(105)+'3'));
    await panel.getByText(/inconsistent width/).waitFor();
    await capture('error');
    await button('Cancel / release').click();
    await panel.getByText(/Released/).waitFor();
    await panel.getByLabel('CSV file').setInputFiles({name:'stop.csv',mimeType:'text/csv',
      buffer:Buffer.from('a,b\n'.repeat(131072))});
    await button('Upload for preview').click();
    await panel.getByText(/bytes received/).waitFor();
    await button('Cancel / release').click();
    await panel.getByText(/Released/).waitFor();
    if (process.env.CSV_LARGE) {
      const buffer=Buffer.from(('a,b,'+'x'.repeat(1018)+'\r\n').repeat(16384));
      const start=Date.now();
      const done=upload(buffer);
      await panel.getByText(/bytes received/).waitFor();
      await capture('upload');
      await done;
      await panel.getByText(/16384 data rows scanned/).waitFor();
      console.log('Browser 16 MiB upload and preview ms',Date.now()-start);
      await capture('sample');
      await button('Cancel / release').click();
      await panel.getByText(/Released/).waitFor();
    }
    assert.deepEqual(errors,[]);
  } finally {
    await browser.close();
  }
})().catch(error=>{console.error(error); process.exitCode=1;});
