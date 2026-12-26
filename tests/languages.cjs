// Test the mobile UI without starting a stream or changing the host configuration.
const {chromium} = require('playwright');
const assert = require('node:assert/strict');

(async () => {
  const browser = await chromium.launch({executablePath: process.env.CHROMIUM || '/usr/bin/chromium'});
  try {
    for (const locale of ['en-US', 'it-IT', 'fr-FR']) {
      const page = await browser.newPage({locale, viewport:{width:428,height:926},isMobile:true,hasTouch:true});
      page.setDefaultTimeout(3500);
      const errors = [];
      page.on('pageerror', e => errors.push(e.message));
      const blocked = locale === 'fr-FR';
      if (blocked) await page.addInitScript(() => Object.defineProperty(window,'localStorage',{get(){throw Error('disabled')}}));
      const italian = locale === 'it-IT';
      const other = italian ? 'en' : 'it';
      let configWrites = 0;
      await page.route('**/api/**', route => {
        const req = route.request(), path = new URL(req.url()).pathname;
        if (path === '/api/info') return route.fulfill({json:{auth_required:true, monitors:[]}});
        if (path === '/api/auth') return req.postDataJSON().pin === '123456'
          ? route.fulfill({json:{token:'test'}})
          : route.fulfill({status:401,json:{error:'invalid_pin'}});
        if (path === '/api/config' && req.method() === 'GET')
          return route.fulfill({json:{monitor_mode:'virtual',position:'left',fps:60,scale:1,width:1920,height:888}});
        configWrites++;
        return route.abort();
      });
      await page.goto(process.env.BC_TEST_URL || 'http://127.0.0.1:19847/');
      await page.waitForSelector('#pin:visible');
      assert.equal(await page.getAttribute('html','lang'),italian?'it':'en');
      assert.equal(await page.textContent('#statusMsg'),italian?'Inserisci il PIN del PC':'Enter the PIN shown on your PC');
      if (process.env.PREVIEW && locale === 'en-US') await page.screenshot({path:process.env.PREVIEW+'/pairing.png'});
      await page.fill('#pin','123');
      await page.click('#btnConnect');
      await page.waitForFunction(()=>['PIN errato','Incorrect PIN'].includes(document.querySelector('#statusMsg').textContent));
      await page.selectOption('#homeLang',other);
      assert.equal(await page.textContent('#statusMsg'),italian?'Incorrect PIN':'PIN errato');
      assert.equal(await page.inputValue('#pin'),'123');
      await page.reload();
      await page.waitForSelector('#pin:visible');
      assert.equal(await page.getAttribute('html','lang'),blocked?'en':other);
      await page.fill('#pin','123456');
      await page.click('#btnPreCfg');
      await page.waitForSelector('#drawer.open');
      await page.selectOption('#settingsLang','en');
      await page.waitForTimeout(350);
      if (process.env.PREVIEW && locale === 'en-US') await page.screenshot({path:process.env.PREVIEW+'/controls.png'});
      await page.click('#smooth');
      const settings = await page.evaluate(()=>readUI());
      assert.equal(settings.fps,120);
      assert.equal(await page.getAttribute('#c_dmg','aria-label'),'Eco when idle');
      assert.equal(await page.textContent('#sum_pos'),'Left');
      await page.evaluate(()=>{
        lastStats=[{encoder:'h264_vaapi'},75,videoStats([{type:'inbound-rtp',kind:'video',id:'v',jitter:.005}])];
        metricsError=null;
        renderLanguage();
      });
      assert.match(await page.textContent('#metrics'),/RTP jitter 5.0 ms/);
      await page.selectOption('#settingsLang','it');
      assert.match(await page.textContent('#metrics'),/Jitter RTP 5.0 ms/);
      assert.equal(await page.textContent('#sum_pos'),'Sinistra');
      assert.deepEqual(await page.evaluate(()=>readUI()),settings);
      await page.click('#btnClose');
      await page.waitForSelector('#confirm.open');
      await page.click('#btnDiscard');
      await page.setViewportSize({width:926,height:428});
      await page.selectOption('#homeLang','en');
      await page.waitForTimeout(350);
      assert.equal(await page.textContent('#statusMsg'),'Ready to connect');
      assert.equal(await page.evaluate(()=>document.querySelector('#overlay').scrollWidth<=innerWidth),true);
      assert.equal(configWrites,0);
      assert.deepEqual(errors,[]);
      console.log(locale,'OK');
      await page.close();
    }
  } finally {await browser.close();}
})().catch(e=>{console.error(e);process.exitCode=1;});
