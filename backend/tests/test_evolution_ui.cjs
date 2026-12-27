const {chromium} = require('playwright');
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');

(async () => {
  const browser = await chromium.launch({headless:true, channel:process.env.UI_TEST_BROWSER || 'msedge'});
  try {
    const page = await browser.newPage({viewport:{width:1280,height:850}});
    await page.addInitScript(() => {
      const bridge=new EventTarget();
      window.chrome=window.chrome||{};
      window.chrome.webview=bridge;
      window.retryReplies=data=>bridge.dispatchEvent(new MessageEvent('message',{data:'retry:'+data}));
      bridge.postMessage=msg=>{
        if(msg==='retry:query')setTimeout(()=>window.retryReplies('ready'),0);
        if(msg==='retry:verify')window.retryReplies('running');
      };
    });
    const errors = [];
    page.on('pageerror', error => errors.push(error.message));
    let overview = {connection:'unconfigured'};
    let overviewStatus = 200;
    let completed = false;
    const input = '读取本周报告';
    const output = '本周报告已就绪。';
    const evidence = {file_read_recovered:true};
    const html = fs.readFileSync(path.join(__dirname,'../apps/web/index.html'),'utf8');
    await page.route('http://ui.test/**', async route => {
      const request = route.request();
      const url = new URL(request.url());
      let body = [];
      if(url.pathname === '/') return route.fulfill({contentType:'text/html',body:html});
      switch(url.pathname){
        case '/v1/evolution/overview': return route.fulfill({status:overviewStatus,json:overview});
        case '/v1/config/llm': body = {provider:'openai',model:'fixture',configured:true,api_key_set:true}; break;
        case '/v1/workspaces': body = {default_workspace:'D:/default',workspaces:[]}; break;
        case '/v1/chat/sessions': body = request.method() === 'POST' ? {id:'ui-evolution'} : {sessions:[{id:'ui-evolution',turns:Number(completed),title:'进化反馈测试'}]}; break;
        case '/v1/chat/history': body = completed ? {turns:[{q:input,a:output}],runs:[{id:700,ts:Date.now(),input,output,status:'DONE',evolution:evidence}]} : {turns:[],runs:[]}; break;
        case '/v1/chat': body = {id:700,display_message:input}; break;
        case '/v1/tasks/700': completed = true; body = {status:'DONE',stage:'completed',output,evolution:evidence}; break;
      }
      return route.fulfill({json:body});
    });

    const url = 'http://ui.test/?desktop=1';
    await page.goto(url);
    const sidebar = page.locator('#nav-evolution');
    const badge = page.locator('#evolution-badge');
    const note = page.locator('#chat-evolution-note');
    const details = page.locator('#evolution-details');
    await page.getByText('未连接',{exact:true}).waitFor();
    await sidebar.click();
    await page.getByText('此 Light Agent 尚未连接进化服务。').waitFor();
    assert.equal(await sidebar.getAttribute('aria-current'),'true');

    overview = {connection:'connected',schema:1,
      strategy:{revision:0,generation:0,min_failures:2,frozen:false},last_change:null,latest_daily:null,
      runtime_retry:{active:false}};
    await page.locator('#evolution-refresh').click();
    await page.getByText('还没有每日评估记录。').waitFor();
    assert.match(await details.textContent(),/累计 2 次/);
    const enable=page.locator('#retry-enable');
    await enable.click({timeout:4000});
    assert.equal(await enable.isDisabled(),true);
    await page.evaluate(()=>window.retryReplies('failed'));
    assert.match(await details.textContent(),/未通过/);
    await enable.click();
    await page.evaluate(()=>window.retryReplies('success'));
    await page.getByText('未确认生效，请刷新后查看。').waitFor({timeout:4000});
    assert.equal(await enable.isEnabled(),true);
    await enable.click();
    overview.runtime_retry={active:true,rollout:null};
    await page.evaluate(()=>window.retryReplies('success'));
    await page.locator('.evolution-runtime[data-active=true]').waitFor({timeout:4000});
    assert.equal(await enable.count(),0);
    overview.runtime_retry={active:false};
    await page.locator('#evolution-refresh').click();
    await enable.waitFor({timeout:4000});
    await page.locator('#nav-newchat').click();
    await page.waitForFunction(() => CHAT_HISTORY_READY.has(CHAT_SESSION));
    assert.equal(await note.isVisible(),false);

    const rollout = {source:'automatic_daily',at:'2026-12-05T11:20:04Z',run_id:1,observed:4,recovered:4};
    overview = {...overview,runtime_retry:{active:true,rollout}};
    await note.getByText('文件读取自动重试已开启',{exact:true}).waitFor({timeout:14000});
    await note.getByRole('button',{name:'查看变化'}).click();
    await details.getByText('每日评估自动启用',{exact:false}).waitFor();
    assert.match(await details.locator('.evolution-runtime').textContent(),/4 \/ 4 个同类失败样本恢复成功/);
    assert.equal(await badge.textContent(),'');
    await page.locator('#nav-newchat').click();

    overview = {connection:'connected',schema:1,
      strategy:{revision:1,generation:1,min_failures:3,frozen:false},
      last_change:{action:'promote',from_min_failures:2,to_min_failures:3,at:'2026-12-05T11:20:03Z',trigger:'daily',audit_samples:12,net_recovery_gain:12,lost_recoveries:0},
      latest_daily:{id:1,date:'2026-12-05',state:'completed',started_at:'2026-12-05T11:20:00Z',finished_at:'2026-12-05T11:20:04Z',stages_completed:11,stages_total:11,outcome:'promoted',holdout:{category:'tool',observed:4,recovered:4}},
      runtime_retry:{active:true,rollout}};
    await page.locator('#chat-input').fill(input);
    await page.getByText('有更新',{exact:true}).waitFor({timeout:14000});
    await note.waitFor();
    assert.equal(await page.locator('#chat-input').inputValue(),input,'polling must preserve a draft');
    await page.locator('#chat-input').press('Enter');
    const proof = page.getByRole('button',{name:'本次任务自动重试后成功读取文件'});
    await proof.waitFor();
    assert.equal(await page.locator('.chat-answer').last().textContent(),output);
    await proof.click();
    await page.getByText('学习策略最近一次更新',{exact:true}).waitFor();
    assert.equal(await badge.textContent(),'');
    assert.deepEqual(await details.locator('.evolution-delta dd').allTextContents(),['2 次','3 次']);
    assert.deepEqual(await details.locator('.evolution-metrics dd').allTextContents(),['12 个','+12','0 个']);
    assert.match(await details.textContent(),/历史回放：4 \/ 4/);
    assert.match(await details.textContent(),/已完成 11 \/ 11 个阶段/);

    await page.reload();
    await proof.waitFor();
    await page.waitForFunction(() => evolutionOverview?.connection === 'connected');
    assert.equal(await note.isVisible(),false,'opening the record marks its version read across reloads');
    assert.equal(await badge.textContent(),'');

    const deployedWorkflow = {name:'label-cleanup',active:true,generation:1,frozen:false,
      event:{action:'promoted',at:'2026-12-07T01:20:00Z'},
      review:{run_id:2,action:'promoted',at:'2026-12-07T01:20:00Z',training_count:4,holdout_count:5,baseline_matches:0,challenger_matches:5}};
    overview = {...overview,learned_workflows:[deployedWorkflow]};
    await page.evaluate(() => loadEvolution());
    await note.getByText('学习工作流已发布 · label-cleanup',{exact:true}).waitFor();
    await note.getByRole('button',{name:'查看变化'}).click();
    const workflows = details.getByRole('region',{name:'学习到的工作流'});
    await workflows.getByText('每日评估后自动发布',{exact:false}).waitFor();
    assert.match(await workflows.textContent(),/原方案 0 \/ 5.*候选方案 5 \/ 5/s);
    if(process.env.UI_EVOLUTION_SCREENSHOT) await page.screenshot({path:process.env.UI_EVOLUTION_SCREENSHOT});
    assert.equal(await badge.textContent(),'');
    await page.reload();
    await page.waitForFunction(() => evolutionOverview?.learned_workflows?.length === 1);
    assert.equal(await note.isVisible(),false,'workflow notifications stay read after restarting the view');

    overview = {...overview,learned_workflows:[{...deployedWorkflow,active:false,generation:2,frozen:true,
      event:{action:'automatic_rollback',at:'2026-12-08T01:20:00Z'},
      review:{...deployedWorkflow.review,run_id:3,action:'automatic_rollback',at:'2026-12-08T01:20:00Z',challenger_matches:0}}]};
    await page.evaluate(() => loadEvolution());
    await note.getByText('学习工作流已回滚 · label-cleanup',{exact:true}).waitFor();

    await page.setViewportSize({width:650,height:540});
    await page.getByRole('button',{name:'显示或隐藏菜单'}).click();
    await sidebar.click();
    await workflows.getByText('验证效果下降后自动回滚',{exact:false}).waitFor();
    assert.equal(await page.locator('#sidebar').evaluate(element => element.classList.contains('open')),false);
    assert.ok(await page.locator('.evolution-view').evaluate(element => element.scrollWidth <= element.clientWidth));
    overviewStatus = 503;
    await page.locator('#evolution-refresh').click();
    await page.getByText('暂时无法读取进化记录，请稍后刷新。').waitFor();
    assert.deepEqual(errors,[]);
    console.log('PASS: desktop evolution notice, persisted read state, audit and daily details, reply evidence, narrow navigation and unavailable state.');
  } finally { await browser.close(); }
})().catch(error => { console.error(error); process.exitCode = 1; });
