
'use strict';
// ═══════════ 状态 ═══════════
const state = { generating:false, persona:'TGAI', theme:'darkly', showThinking:true, funMode:false,
                config:{}, personas:[], darkThemes:['darkly','cyborg','vapor','solar','superhero','dark'],
                subCards:{}, askCards:null };
const $ = id => document.getElementById(id);

// ═══════════ 主题 ═══════════
const ALL_THEMES = ['darkly','cyborg','vapor','solar','superhero',
                    'flatly','litera','cosmo','minty','lumen','sandstone','yeti',
                    'pulse','united','journal','simplex','cerulean'];
function applyTheme(name){
  // 每个主题都有专属配色类 body.theme-<name>（CSS 定义）；浅色主题额外加 body.light
  document.body.classList.remove('light');
  ALL_THEMES.forEach(t=>document.body.classList.remove('theme-'+t));
  document.body.classList.add('theme-'+name);
  if(!state.darkThemes.includes(name)) document.body.classList.add('light');
  state.theme = name;
  document.querySelectorAll('.theme-cell').forEach(c => c.classList.toggle('active', c.dataset.t === name));
}
async function saveTheme(name){
  try{ await fetch('/api/web/theme',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({theme:name})}); }
  catch(e){ console.warn('主题保存失败', e); }
}

// ═══════════ 设置抽屉 Tab ═══════════
const TAB_LOADERS = { api: loadApiConfig, qq: loadChatbotsTab, security: loadSecurityConfig,
                      skills: loadSkills, plugins: loadPlugins, tasks: loadTasks,
                      persona: loadPersonaTab, general: loadGeneralTab, models: loadModels,
                      model_selector: loadModelSelector, multiagent: loadMultiAgent,
                      hardware: loadHardware, bridge: loadBridgeTab };
document.querySelectorAll('.d-tab').forEach(t=>{
  t.addEventListener('click',()=>{
    document.querySelectorAll('.d-tab').forEach(x=>x.classList.remove('active'));
    t.classList.add('active');
    document.querySelectorAll('.d-tabpage').forEach(p=>p.classList.add('hidden'));
    const page=$('tab-'+t.dataset.tab);
    if(page) page.classList.remove('hidden');
    const fn=TAB_LOADERS[t.dataset.tab];
    if(fn) fn();
  });
});

// ═══════════ 技能管理 ═══════════
async function loadSkills(){
  const box=$('skillsList'); box.innerHTML='<div class="item-card" style="text-align:center;color:var(--muted)">加载中…</div>';
  const dirsEl=$('cfg_skills_dirs');
  if(dirsEl){
    const dirs=state.config.skills_dirs;
    dirsEl.value=Array.isArray(dirs)?dirs.join(', '):(dirs||'./skills');
  }
  const r=await api2('/api/web/skills');
  const list=(r.success&&r.data.skills)||[];
  if(!list.length){ box.innerHTML='<div class="item-card" style="text-align:center;color:var(--muted)">暂无技能（查看 ./skills 目录）</div>'; return; }
  box.innerHTML=list.map(s=>`<div class="item-card"><div class="ic-t">🧩 ${s.name}
    <span style="font-size:11px;color:var(--muted);font-weight:400">v${s.version||'1.0.0'}</span></div>
    <div class="ic-d">${s.description||'无描述'}</div>
    <div class="ic-ops"><button class="mini-btn" onclick="skillDetail('${s.name}')">查看说明</button></div></div>`).join('');
}
function readSkillsDirs(){
  const raw=($('cfg_skills_dirs').value||'').split(/[,;]/).map(s=>s.trim()).filter(Boolean);
  return raw.length?raw:['./skills'];
}
async function saveSkillsDirs(){
  const dirs=readSkillsDirs();
  const r=await api2('/api/web/config',{method:'POST',body:JSON.stringify({config:{skills_dirs:dirs}})});
  if(r.success){ state.config.skills_dirs=dirs; setMsg('skillDirsMsg','技能目录已保存 ✓',false,true); }
  else setMsg('skillDirsMsg',r.error||'保存失败',true);
  return r.success;
}
async function openSkillsFolder(){
  const dirs=readSkillsDirs();
  const r=await api2('/api/web/open_folder',{method:'POST',body:JSON.stringify({path:dirs[0]||'./skills'})});
  if(!r.success) alert(r.error||'打开失败');
}
async function skillDetail(name){
  const r=await api2('/api/web/skills/'+encodeURIComponent(name));
  if(!r.success){ alert(r.error||'读取失败'); return; }
  const w=window.open('','_blank');
  if(w){ w.document.write('<pre style="font-size:13px;line-height:1.8;padding:20px;white-space:pre-wrap">'+escapeHtml(r.data.content||'')+'</pre>'); }
}
function escapeHtml(s){ return (s||'').replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;'); }

// ═══════════ 定时任务 ═══════════
async function loadTasks(){
  const box=$('tasksList'); box.innerHTML='<div class="item-card" style="text-align:center;color:var(--muted)">加载中…</div>';
  const r=await api2('/api/web/tasks');
  const list=(r.success&&r.data.tasks)||[];
  if(!list.length){ box.innerHTML='<div class="item-card" style="text-align:center;color:var(--muted)">暂无定时任务</div>'; return; }
  box.innerHTML=list.map(t=>`<div class="item-card"><div class="ic-t">
    ${t.enabled?'<span class="dot ok"></span>':'<span class="dot idle"></span>'}${escapeHtml(String(t.message||'').slice(0,30))}</div>
    <div class="ic-meta"><span>${t.trigger}</span><span>${t.trigger_args?JSON.stringify(t.trigger_args):''}</span></div>
    <div class="ic-ops">
      <button class="mini-btn" onclick="toggleTask('${t.id}',${!t.enabled})">${t.enabled?'停用':'启用'}</button>
      <button class="mini-btn" onclick="confirmAction(this,'确认删除？',()=>delTask('${t.id}'))">删除</button>
    </div></div>`).join('');
}
async function addTask(){
  const msg=$('tk_msg').value.trim();
  const type=$('tk_type').value;
  const arg=$('tk_arg').value.trim();
  if(!msg){ setMsg('tkMsg','请输入任务内容',true); return; }
  const payload={message:msg,trigger:type,trigger_args:{}};
  if(type==='interval'){ const s=parseInt(arg)||3600; payload.trigger_args.seconds=s; }
  else if(type==='cron'){ payload.trigger_args.cron=arg||'0 */6 * * *'; }
  else if(type==='date'){
    if(!arg){ setMsg('tkMsg','请填写执行时间（YYYY-MM-DD HH:MM:SS）',true); return; }
    payload.trigger_args.run_date=arg;
  }
  const r=await api2('/api/web/tasks',{method:'POST',body:JSON.stringify(payload)});
  if(r.success){ setMsg('tkMsg','任务已添加 ✓',false,true); $('tk_msg').value=''; loadTasks(); }
  else setMsg('tkMsg',r.error||'添加失败',true);
}
async function toggleTask(id,enabled){
  const r=await api2('/api/web/tasks/'+id+'/toggle',{method:'POST',body:JSON.stringify({enabled})});
  if(!r.success) alert(r.error||'切换失败');
  loadTasks();
}
async function delTask(id){
  const r=await api2('/api/web/tasks/'+id,{method:'DELETE'});
  if(!r.success) alert(r.error||'删除失败');
  loadTasks();
}
$('tk_type').addEventListener('change',()=>{
  const t=$('tk_type').value;
  $('tk_arg_label').textContent = t==='cron' ? 'Cron 表达式' : t==='date' ? '时间 (YYYY-MM-DD HH:MM:SS)' : '间隔（秒）';
  $('tk_arg').placeholder = t==='cron' ? '0 */6 * * *' : t==='date' ? '2026-01-01 08:00:00' : '3600';
});

// ═══════════ 插件管理 ═══════════
async function loadPlugins(){
  const box=$('pluginsList'); box.innerHTML='<div class="item-card" style="text-align:center;color:var(--muted)">加载中…</div>';
  const r=await api2('/api/web/plugins');
  const list=(r.success&&r.data.plugins)||[];
  if(!list.length){ box.innerHTML='<div class="item-card" style="text-align:center;color:var(--muted)">暂无插件</div>'; return; }
  box.innerHTML=list.map(p=>`<div class="item-card"><div class="ic-t">
    ${p.enabled?'<span class="dot ok"></span>':'<span class="dot idle"></span>'}${escapeHtml(p.name)}
    <span style="font-size:11px;color:var(--muted);font-weight:400">v${p.version||''}</span></div>
    <div class="ic-d">${escapeHtml(p.description||'')}</div>
    <div class="ic-meta"><span>${p.source||''}</span><span>${p.id}</span></div>
    <div class="ic-ops">
      <button class="mini-btn ${p.enabled?'':'primary'}" onclick="pluginAction('${p.id}','${p.enabled?'disable':'enable'}')">${p.enabled?'停用':'启用'}</button>
      <button class="mini-btn" onclick="pluginAction('${p.id}','reload')">重载</button>
      <button class="mini-btn danger" onclick="pluginAction('${p.id}','unload')">卸载</button>
    </div></div>`).join('');
}
async function openPluginsFolder(){
  const r=await api2('/api/web/open_folder',{method:'POST',body:JSON.stringify({path:'./plugins'})});
  if(!r.success) alert(r.error||'打开失败');
}
async function reloadAllPlugins(){
  const r=await api2('/api/web/plugins');
  if(!r.success){ alert(r.error||'读取插件失败'); return; }
  const list=(r.data&&r.data.plugins)||[];
  let ok=0, fail=[];
  for(const p of list){
    const rr=await api2('/api/web/plugins/'+encodeURIComponent(p.id)+'/action',{method:'POST',body:JSON.stringify({action:'reload'})});
    if(rr.success) ok++; else fail.push(p.name);
  }
  await loadPlugins();
  alert(`已重载 ${ok} 个插件${fail.length?'，失败: '+fail.join(', '):''}`);
}
async function pluginAction(id,action){
  const r=await api2('/api/web/plugins/'+id+'/action',{method:'POST',body:JSON.stringify({action})});
  if(r.success) loadPlugins();
  else alert(r.error||'操作失败');
}
// AI 生成技能 / 生成插件 / 翻译插件
async function genSkill(){
  const prompt=$('skillGenPrompt').value.trim();
  if(!prompt){ setMsg('skillGenMsg','请输入技能描述',true); return; }
  const dirsOk=await saveSkillsDirs();
  if(!dirsOk){ setMsg('skillGenMsg','技能目录保存失败，已取消生成',true); return; }
  setMsg('skillGenMsg','🤖 AI 正在生成技能…（可能需要 1-2 分钟）',false,false);
  const r=await api2('/api/web/skills/generate',{method:'POST',body:JSON.stringify({prompt})});
  if(r.success){ setMsg('skillGenMsg',r.data.message+' ✓',false,true); loadSkills(); }
  else setMsg('skillGenMsg','失败: '+(r.error||''),true);
}
async function genPlugin(){
  const desc=$('pluginGenDesc').value.trim();
  if(!desc){ setMsg('pluginGenMsg','请输入插件描述',true); return; }
  setMsg('pluginGenMsg','🤖 AI 正在生成插件…（可能需要 1-2 分钟）',false,false);
  const r=await api2('/api/web/plugins/generate',{method:'POST',body:JSON.stringify({description:desc})});
  if(r.success){ setMsg('pluginGenMsg',r.data.message+' ✓',false,true); loadPlugins(); }
  else setMsg('pluginGenMsg','失败: '+(r.error||''),true);
}
async function translatePlugin(){
  const path=$('pluginTrPath').value.trim();
  const type=$('pluginTrType').value;
  if(!path){ setMsg('pluginTrMsg','请输入源插件路径',true); return; }
  setMsg('pluginTrMsg','🌐 AI 正在翻译插件…（可能需要 1-2 分钟）',false,false);
  const r=await api2('/api/web/plugins/translate',{method:'POST',body:JSON.stringify({path,source_type:type})});
  if(r.success){ setMsg('pluginTrMsg',r.data.message+' ✓',false,true); loadPlugins(); }
  else setMsg('pluginTrMsg','失败: '+(r.error||''),true);
}

// ═══════════ 本地模型 ═══════════
async function loadModels(){
  const cur=$('cfg_local_model2'); if(cur) cur.value=state.config.local_model||'';
  const box=$('modelsList'); box.innerHTML='<div class="item-card" style="text-align:center;color:var(--muted)">加载中…</div>';
  const r=await api2('/api/web/models');
  const models=(r.success&&r.data.models)||{};
  const names=Object.keys(models);
  if(!names.length){ box.innerHTML='<div class="item-card" style="text-align:center;color:var(--muted)">未登记模型</div>'; return; }
  box.innerHTML=names.map(n=>`<div class="item-card"><div class="ic-t">🎯 ${escapeHtml(n)}</div>
    <div class="ic-d">${escapeHtml((models[n].path||''))}</div>
    <div class="ic-ops"><button class="mini-btn primary" onclick="useModel('${encodeURIComponent(n)}')">✅ 使用</button>
    <button class="mini-btn danger" onclick="confirmAction(this,'确认删除？',()=>delModel('${encodeURIComponent(n)}'))">删除</button></div></div>`).join('');
}
async function useModel(nameEnc){
  const name=decodeURIComponent(nameEnc);
  const r=await api2('/api/web/config',{method:'POST',body:JSON.stringify({config:{local_model:name,main_model_type:'local'}})});
  if(r.success){
    state.config.local_model=name; state.config.main_model_type='local';
    const a=$('cfg_local_model'); if(a) a.value=name;
    const t=$('cfg_main_model_type'); if(t) t.value='local';
    setMsg('mdMsg','已切换到本地模型：'+name+'（下一轮对话生效）✓',false,true);
    loadModels();
  }else setMsg('mdMsg',r.error||'切换失败',true);
}
async function addModel(){
  const name=$('md_name').value.trim(), path=$('md_path').value.trim();
  if(!name||!path){ setMsg('mdMsg','请填写名称与路径',true); return; }
  const r=await api2('/api/web/models',{method:'POST',body:JSON.stringify({name,path})});
  if(r.success){ setMsg('mdMsg','已登记 ✓',false,true); $('md_name').value=''; $('md_path').value=''; loadModels(); }
  else setMsg('mdMsg',r.error||'失败',true);
}
async function deployRecommended(){
  setMsg('mdMsg','正在检测硬件并获取推荐模型…',false,false);
  const h=await api2('/api/web/setup/hardware');
  const models=(h.success&&h.data.models)||[];
  if(!models.length){ setMsg('mdMsg','没有可用的推荐模型（检查 model_recommendations.json）',true); return; }
  const m=models[0];
  const label=m.display_name||m.name||'推荐模型';
  if(!confirm(`将部署推荐模型：${label}\n大小约 ${m.size||'未知'}，可能需要下载较长时间。继续？`)) return;
  const r=await api2('/api/web/setup/deploy',{method:'POST',body:JSON.stringify({model:m.name})});
  if(r.success) setMsg('mdMsg',`已开始部署 ${label}（后台下载，完成后会出现在模型列表）✓`,false,true);
  else setMsg('mdMsg',r.error||'部署启动失败',true);
}
async function delModel(nameEnc){
  const name=decodeURIComponent(nameEnc);
  const r=await api2('/api/web/models/'+encodeURIComponent(name),{method:'DELETE'});
  if(!r.success) alert(r.error||'删除失败');
  loadModels();
}
async function loadOllama(){
  const box=$('ollamaList'); box.innerHTML='<div class="item-card" style="text-align:center;color:var(--muted)">查询中…</div>';
  const r=await api2('/api/web/models/ollama');
  const list=(r.success&&r.data.models)||[];
  if(!list.length){ box.innerHTML='<div class="item-card" style="text-align:center;color:var(--muted)">未检测到 Ollama 或暂无模型</div>'; return; }
  box.innerHTML=list.map(n=>`<div class="item-card" style="padding:8px 13px;display:flex;align-items:center;gap:8px"><div class="ic-t" style="font-weight:600;flex:1">${escapeHtml(n)}</div><button class="mini-btn primary" onclick="useModel('${encodeURIComponent(n)}')">✅ 使用</button></div>`).join('');
}

// ═══════════ 手机桥接 ═══════════
async function loadBridgeTab(){
  loadBridgeStatus(); loadBridgeKey(); loadBridgeDevices();
}
async function loadBridgeStatus(){
  const r=await api2('/api/web/bridge/status');
  const lb=$('bridgeStateLabel');
  lb.textContent = r.success && r.data.running ? '状态：运行中（5001）' : '状态：未运行';
  lb.style.color = r.success && r.data.running ? 'var(--success)' : 'var(--sub)';
}
async function bridgeStart(){
  const r=await api2('/api/web/bridge/start',{method:'POST'});
  setMsg('bridgeMsg', r.success?'桥接服务已启动 (端口 5001) ✓':'启动失败: '+(r.error||''), !r.success, r.success);
  loadBridgeStatus();
}
async function bridgeStop(){
  await api2('/api/web/bridge/stop',{method:'POST'});
  setMsg('bridgeMsg','桥接服务已停止',false,true);
  loadBridgeStatus();
}
async function loadBridgeKey(){
  const r=await api2('/api/web/config');
  if(r.success){ $('bridge_key').value=r.data.config.bridge_api_key||''; state.config.bridge_api_key=r.data.config.bridge_api_key||''; }
  $('bridgeCode').textContent = r.success&&r.data.config.bridge_code ? r.data.config.bridge_code : '（未生成）';
}
async function saveBridgeKey(){
  const key=$('bridge_key').value.trim();
  const r=await api2('/api/web/config',{method:'POST',body:JSON.stringify({config:{bridge_api_key:key}})});
  if(r.success) state.config.bridge_api_key=key;
  setMsg('bridgeMsg', r.success?'令牌已保存 ✓':'保存失败', !r.success, r.success);
  loadBridgeStatus();
}
async function genBridgeKey(){
  const key='tg_'+Math.random().toString(36).slice(2,10);
  $('bridge_key').value=key;
  const r=await api2('/api/web/config',{method:'POST',body:JSON.stringify({config:{bridge_api_key:key}})});
  if(r.success) state.config.bridge_api_key=key;
  setMsg('bridgeMsg', r.success?'随机令牌已生成并保存 ✓':'保存失败', !r.success, r.success);
}
async function genBridgeCode(){
  const code=String(Math.floor(100000+Math.random()*900000));
  const r=await api2('/api/web/config',{method:'POST',body:JSON.stringify({config:{bridge_code:code}})});
  if(r.success){ $('bridgeCode').textContent=code; setMsg('bridgeMsg','验证码已生成: '+code,false,true); }
  else setMsg('bridgeMsg','生成失败',true);
}
async function loadBridgeDevices(){
  // One glance should answer "is everything connected": a banner for the whole link and one row per device, coloured
  // by state, instead of a plain device count.
  const rs=await api2('/api/web/bridge/status');
  const running=!!(rs.success&&rs.data&&rs.data.running);
  const rc=await api2('/api/clients');
  const list=(rc.success&&rc.data&&rc.data.clients)||[];
  const glasses=list.filter(d=>d.kind==='glasses');
  const phones=list.filter(d=>d.kind==='phone');
  const gOn=glasses.some(d=>d.online);
  const pOn=phones.some(d=>d.online);
  let level='bad', text='未连接', detail='桥接服务未运行';
  if(running&&gOn&&pOn){ level='ok'; text='眼镜 + 手机 已连接'; detail='三方链路正常'; }
  else if(running&&gOn){ level='warn'; text='眼镜已连接，手机未上线'; detail='手机打开 TGH App 即可'; }
  else if(running&&pOn){ level='warn'; text='手机已连接，眼镜未上线'; detail='检查眼镜电量与 Wi-Fi'; }
  else if(running){ level='warn'; text='桥接已运行，暂无设备'; detail='等待设备上线'; }
  const colors={ok:'#3fd68a',warn:'#f0b429',bad:'#e5534b'};
  const dot=$('linkDot'), sum=$('linkSummary'), det=$('linkDetail'), box=$('linkDevices');
  if(dot){ dot.style.background=colors[level]; sum.textContent=text; sum.style.color=colors[level]; det.textContent=detail; }
  const mk=(label,on,extra,color)=>`<div style="display:flex;align-items:center;gap:8px;padding:8px 10px;border-radius:8px;background:rgba(255,255,255,.03)">
      <span style="width:8px;height:8px;border-radius:50%;background:${on?color:'#666'};display:inline-block"></span>
      <b style="font-size:13px;min-width:52px">${label}</b>
      <span style="font-size:12px;color:${on?color:'var(--sub)'}">${on?'在线':'离线'}</span>
      <span style="font-size:12px;color:var(--sub);margin-left:auto">${extra}</span>
    </div>`;
  const g=glasses[0], ph=phones[0];
  if(box){
    box.innerHTML=[
      mk('眼镜', gOn, g?((g.ip||'')+' '+(g.idle_s!=null?Math.round(g.idle_s)+'s':'')):'—', '#3fd68a'),
      mk('手机', pOn, ph?((ph.ip||'')+' '+(ph.idle_s!=null?Math.round(ph.idle_s)+'s':'')):'—', '#4a9eff'),
      mk('桥接', running, running?'端口 5001':'未启动', '#3fd68a')
    ].join('');
  }
  const cnt=$('bridgeDevCount'); if(cnt) cnt.textContent='已连接设备数：'+list.length;
}
async function bridgeOneClick(){
  setMsg('bridgeMsg','正在连接…');
  await api2('/api/web/bridge/start',{method:'POST'});
  await loadBridgeStatus();
  await loadBridgeDevices();
  setMsg('bridgeMsg','已尝试建立连接；设备上线后状态会自动刷新 ✓',false,true);
}
setInterval(()=>{ try{ if(!document.hidden) loadBridgeDevices(); }catch(e){} }, 5000);
// 购物助手（复用 Tools 的电商接口）
async function shopLogin(platform){
  const pnames={jd:'京东',taobao:'淘宝',pdd:'拼多多'};
  setMsg('bridgeMsg', `正在打开${pnames[platform]||platform}登录页…`);
  const r=await api2('/api/tools/execute',{method:'POST',body:JSON.stringify({tool:'shop_open_login',tool_input:{platform:platform}})});
  if(r.success) setMsg('bridgeMsg', (r.data.result||'').slice(0,200), false, true);
  else setMsg('bridgeMsg', '操作失败: '+(r.error||''), true);
}
async function shopStatus(){
  setMsg('bridgeMsg','正在检查电商登录状态…');
  const r=await api2('/api/tools/execute',{method:'POST',body:JSON.stringify({tool:'shop_login_status',tool_input:{}})});
  if(r.success) setMsg('bridgeMsg', (r.data.result||'').slice(0,300), false, true);
  else setMsg('bridgeMsg', '查询失败: '+(r.error||''), true);
}
async function loadMultiAgent(){
  const r=await api2('/api/web/multiagent');
  if(r.success){
    $('ma_enabled').checked=!!r.data.enabled;
    $('ma_planner').value=r.data.planner||'';
    $('ma_worker').value=r.data.worker||'';
    $('ma_reviewer').value=r.data.reviewer||'';
  }
}
async function saveMultiAgent(){
  const body={enabled:$('ma_enabled').checked,planner:$('ma_planner').value.trim(),
    worker:$('ma_worker').value.trim(),reviewer:$('ma_reviewer').value.trim()};
  const r=await api2('/api/web/multiagent',{method:'POST',body:JSON.stringify(body)});
  setMsg('maMsg', r.success?(body.enabled?'多Agent已启用，下一次对话生效 ✓':'多Agent已关闭 ✓'):('保存失败: '+(r.error||'')), !r.success, r.success);
}
async function loadHardware(){
  const box=$('hwInfo');
  const r=await api2('/api/web/hardware');
  if(!r.success){ box.innerHTML='<div class="item-card" style="color:var(--muted);font-size:12px">'+(r.error||'加载失败')+'</div>'; return; }
  const d=r.data;
  const ip=$('hwRobotIp'); if(ip) ip.value=d.robot.ip||'192.168.4.1';
  const port=$('hwRobotPort'); if(port) port.value=d.robot.port||81;
  box.innerHTML=`<div class="item-card">
    <div class="hw-row"><span>🤖 机器人</span><b>${d.robot.connected?'<span class="dot ok"></span>已连接':'<span class="dot bad"></span>未连接'} ${d.robot.ip}:${d.robot.port}</b></div>
    <div class="hw-row"><span>🕶️ 智能眼镜</span><b>${d.glasses.connected?'<span class="dot ok"></span>已连接':'<span class="dot bad"></span>未连接'}</b></div>
    <div class="hw-row"><span>🔊 TTS 语音</span><b><span class="dot ok"></span>可用</b></div>
    <div class="hw-row"><span>🎙️ STT 识别</span><b>${d.stt_configured?'<span class="dot ok"></span>已配置':'<span class="dot idle"></span>未配置'}</b></div>
    <div class="hw-row"><span>🗣️ 唤醒词</span><b>${escapeHtml(d.wake_word||'TGAI')}</b></div>
  </div>`;
  loadTgosSdk();
}
async function loadTgosSdk(){
  const box=$('tgosSdkInfo'); if(!box) return;
  const r=await api2('/api/web/tgos_sdk');
  if(!r.success){ box.innerHTML='<div class="item-card" style="color:var(--muted);font-size:12px">'+(r.error||'加载失败')+'</div>'; return; }
  const d=r.data;
  if(!d.exists){
    box.innerHTML='<div class="item-card" style="font-size:12px;color:var(--muted)">未找到 tgos-sdk 目录（请确认它与 TG HELPER 一起分发，或设置环境变量 TGOS_SDK_DIR）。</div>';
    return;
  }
  const boards=(d.boards||[]).map(b=>escapeHtml(b)).join('、')||'—';
  const docs=(d.docs||[]).length;
  box.innerHTML=`<div class="item-card">
    <div class="hw-row"><span>🧩 TGOS SDK</span><b>v${escapeHtml(d.version||'?')} · ${d.framework_files||0} 个框架文件</b></div>
    <div class="hw-row"><span>📐 参考板级</span><b>${boards}</b></div>
    <div class="hw-row"><span>📚 文档</span><b>${docs} 篇（架构/适配/构建/应用开发）</b></div>
    <div class="hw-row"><span>🛠️ 构建工具</span><b>${d.mpy_cross?'已内置 mpy-cross':'未内置 mpy-cross'} · setup/build 脚本</b></div>
    <div class="hw-row"><span>📁 路径</span><b style="word-break:break-all;font-weight:400">${escapeHtml(d.path||'')}</b></div>
  </div>`;
}
async function openTgosSdk(){
  const r=await api2('/api/web/tgos_sdk/open',{method:'POST',body:'{}'});
  setCfgMsg2('tgosSdkMsg', r.success?'已打开 tgos-sdk 目录 ✓':'打开失败: '+(r.error||''), !r.success, r.success);
}
async function openTgosSdkDoc(doc){
  const r=await api2('/api/web/tgos_sdk/open_doc',{method:'POST',body:JSON.stringify({doc})});
  setCfgMsg2('tgosSdkMsg', r.success?'已打开文档 ✓':'打开失败: '+(r.error||''), !r.success, r.success);
}
async function hwConnect(device){
  const body={device};
  if(device==='robot'){
    body.ip=$('hwRobotIp').value.trim();
    body.port=parseInt($('hwRobotPort').value)||81;
  }else{
    body.ip=$('hwGlassesIp').value.trim();
  }
  const r=await api2('/api/web/hardware/connect',{method:'POST',body:JSON.stringify(body)});
  setCfgMsg2('hwMsg', r.success?'连接成功 ✓':'连接失败: '+(r.error||''), !r.success, r.success);
  loadHardware();
}
async function hwDisconnect(device){
  const r=await api2('/api/web/hardware/disconnect',{method:'POST',body:JSON.stringify({device})});
  setCfgMsg2('hwMsg', r.success?'已断开':'断开失败: '+(r.error||''), !r.success, r.success);
  loadHardware();
}
async function hwSend(device){
  const text=(device==='robot'?$('hwRobotText'):$('hwGlassesText')).value.trim();
  if(!text){ setCfgMsg2('hwMsg','请输入要发送的文字',true); return; }
  const r=await api2('/api/web/hardware/send',{method:'POST',body:JSON.stringify({device,text})});
  setCfgMsg2('hwMsg', r.success?'已发送 ✓':'发送失败: '+(r.error||''), !r.success, r.success);
}
async function hwActionSend(){
  const action=$('hwAction').value.trim();
  if(!action){ setCfgMsg2('hwMsg','请输入动作名',true); return; }
  const r=await api2('/api/web/hardware/send',{method:'POST',body:JSON.stringify({device:'robot',action})});
  setCfgMsg2('hwMsg', r.success?'动作已执行 ✓':'执行失败: '+(r.error||''), !r.success, r.success);
}
async function loadBridge(){
  const box=$('bridgeInfo');
  const r=await api2('/api/bridge/info');
  if(!r.success){ box.innerHTML='<div class="item-card" style="color:var(--muted);font-size:12px">桥接服务未启动</div>'; return; }
  const d=r.data;
  box.innerHTML=`<div class="item-card">
    <div class="hw-row"><span>桥接服务</span><b><span class="dot ok"></span>${escapeHtml(d.name||'')}</b></div>
    <div class="hw-row"><span>版本</span><b>${escapeHtml(d.version||'')}</b></div>
    <div class="hw-row"><span>主机名</span><b>${escapeHtml(d.hostname||'')}</b></div>
    <div class="hw-row"><span>API 认证</span><b>${d.auth_required?'需要':'无需'}</b></div>
    <div class="hw-row"><span>能力</span><b>${(d.features||[]).join(', ')}</b></div>
  </div>`;
}

function setMsg(id,t,isErr,isOk){ const m=$(id); m.textContent=t; m.className='msg-bar '+(isErr?'err':isOk?'ok':''); }
async function api2(url,opts={}){
  try{
    const key=(state.config&&state.config.bridge_api_key)||'';
    const headers={'Content-Type':'application/json', ...(key?{'X-API-Key':key}:{}), ...(opts.headers||{})};
    const r=await fetch(url,{...opts,headers});
    return await r.json();
  }catch(e){ return {success:false,error:'网络错误: '+e.message}; }
}
// 按钮二次确认（替代浏览器 confirm 弹窗）
function confirmAction(btn, msg, fn){
  if(btn.dataset.arm==='1'){
    btn.dataset.arm=''; btn.textContent=btn.dataset.orig; btn.classList.remove('danger-arm');
    fn();
    return;
  }
  btn.dataset.arm='1'; btn.dataset.orig=btn.textContent; btn.classList.add('danger-arm');
  btn.textContent='⚠️ '+(msg||'确认？');
  setTimeout(()=>{ if(btn.dataset.arm==='1'){ btn.dataset.arm=''; btn.textContent=btn.dataset.orig; btn.classList.remove('danger-arm'); } },3000);
}

// ═══════════ 初始化 ═══════════
// ═══════════ 首启引导（setup wizard：依赖/硬件/模型/API） ═══════════
state.setup={show:false,step:0,deps:[],hw:null,models:[],selModel:'',deploy:false,
  cfg:{api_key:'',base_url:'',model:''},busy:false};
const SETUP_STEPS=['欢迎','依赖','硬件','模型','API','完成'];
function setupStepsHtml(){
  return SETUP_STEPS.map((s,i)=>`<span class="setup-step-dot ${i<state.setup.step?'done':''} ${i===state.setup.step?'on':''}" title="${s}"></span>`).join('');
}
async function checkSetup(){
  try{
    const r=await api2('/api/web/setup/status');
    if(r.success && (!r.data.configured || !r.data.all_deps_ok)){
      state.setup.deps=r.data.missing_deps||[];
      showSetup();
    }
  }catch(e){}
}
function showSetup(){ state.setup.step=0; $('setupOverlay').classList.remove('hidden'); renderSetup(); }
function hideSetup(){ $('setupOverlay').classList.add('hidden'); }
function setupNav(prev,next){
  const n=$('setupNav'); n.innerHTML='';
  if(prev){ const b=document.createElement('button'); b.className='setup-btn ghost'; b.textContent='← 上一步'; b.onclick=prev; n.appendChild(b); }
  if(next){ const b=document.createElement('button'); b.className='setup-btn'; b.textContent=next.label; b.onclick=next.fn; b.disabled=!!next.disabled; n.appendChild(b); }
}
function renderSetup(){
  $('setupSteps').innerHTML=setupStepsHtml();
  const body=$('setupBody'); const s=state.setup;
  if(s.step===0){
    body.innerHTML=`<div class="setup-done">
      <div class="big">👋</div><h3>欢迎使用 TG HELPER</h3>
      <p>您的全能 AI 私人助手。<br>首次使用需要完成：依赖检查、硬件检测、模型与 API 设置。<br>配置完成后即可直接进入界面。</p></div>`;
    setupNav(null,{label:'开始配置 →',fn:()=>{s.step=1;renderSetup();}});
  }else if(s.step===1){
    body.innerHTML=`<div class="setup-h">依赖检查</div>
      <div class="setup-sub">以下库是 TG HELPER 运行所需，缺失的将一键安装（多源加速）。</div>
      <div class="setup-dep-list">${(s.deps.length?s.deps:['（无需安装）']).map(p=>`<div class="setup-dep ${!s.deps.length?'ok':''}"><span class="st"></span>${p}</div>`).join('')}</div>
      <div class="setup-log hidden" id="setupLog"></div>
      <div class="setup-err hidden" id="setupDepErr"></div>`;
    setupNav({fn:()=>{s.step=0;renderSetup();},label:'← 上一步'},
      s.deps.length?{label:'一键安装依赖',fn:()=>startInstall()}:{label:'下一步 →',fn:()=>{s.step=2;renderSetup();}});
  }else if(s.step===2){
    body.innerHTML=`<div class="setup-h">硬件检测</div><div class="setup-sub">正在检测你的电脑硬件...</div><div id="setupHw"></div>`;
    setupNav({fn:()=>{s.step=1;renderSetup();},label:'← 上一步'},{label:'下一步 →',fn:()=>{s.step=3;renderSetup();}});
    api2('/api/web/setup/hardware').then(r=>{
      if(r.success){
        s.hw=r.data.hardware; s.models=r.data.models||[];
        const h=s.hw;
        $('setupHw').innerHTML=`<div class="setup-hw">
          <b>CPU:</b> ${h.cpu.name}（${h.cpu.cores} 核）<br>
          <b>内存:</b> ${(h.memory||0).toFixed(1)} GB<br>
          <b>GPU:</b> ${h.gpu.name}（${h.gpu.memory_mb} MB）<br>
          <b>硬件等级:</b> ${String(h.grade||'').toUpperCase()}</div>
          <div class="setup-sub">根据硬件情况推荐以下本地模型（可选）：</div>
          ${s.models.length?`<table class="setup-table"><tr><th>模型</th><th>参数规模</th><th>推荐内存</th></tr>${
            s.models.map(m=>`<tr><td>${m.name}</td><td>${m.size}</td><td>${m.ram}GB</td></tr>`).join('')}</table>`
            :'<div class="setup-sub">当前硬件无推荐模型，可跳过本地部署。</div>'}`;
      }else{
        $('setupHw').innerHTML='<div class="setup-err">硬件检测失败：'+(r.error||'')+'</div>';
      }
    });
  }else if(s.step===3){
    const opts=(s.models&&s.models.length)?s.models.map(m=>`<option value="${m.name}">${m.name}</option>`).join(''):'<option value="">（不部署本地模型）</option>';
    body.innerHTML=`<div class="setup-h">本地模型（可选）</div>
      <div class="setup-sub">可部署一个本地模型用于离线对话；也可跳过，使用云端 API。</div>
      <div class="setup-field"><label>选择要部署的本地模型</label><select id="setupModelSel">${opts}</select></div>
      <div class="setup-field"><label><input type="checkbox" id="setupDeploy" checked> 配置完成后立即部署</label></div>`;
    setupNav({fn:()=>{s.step=2;renderSetup();},label:'← 上一步'},{label:'下一步 →',fn:()=>{
      s.selModel=$('setupModelSel').value; s.deploy=$('setupDeploy').checked; s.step=4; renderSetup();
    }});
  }else if(s.step===4){
    body.innerHTML=`<div class="setup-h">API 配置（云端模型）</div>
      <div class="setup-sub">配置后即可与 AI 对话。暂时不填也可以先进界面，稍后在「设置」中补充。</div>
      <div class="setup-field"><label>API Key</label><input id="setupKey" type="password" placeholder="sk-..." value="${s.cfg.api_key}"></div>
      <div class="setup-field"><label>Base URL</label><input id="setupUrl" placeholder="https://api.deepseek.com/v1" value="${s.cfg.base_url||'https://api.deepseek.com/v1'}"></div>
      <div class="setup-field"><label>模型名称</label><input id="setupModel" placeholder="deepseek-chat" value="${s.cfg.model}"></div>`;
    setupNav({fn:()=>{s.step=3;renderSetup();},label:'← 上一步'},{label:'完成配置 🎉',fn:()=>finishSetup()});
  }
}
async function startInstall(){
  const s=state.setup; if(s.busy) return; s.busy=true;
  const log=$('setupLog'); const err=$('setupDepErr');
  log.classList.remove('hidden'); err.classList.add('hidden'); log.textContent='';
  const nav=$('setupNav'); nav.innerHTML='';
  try{
    const r=await api2('/api/web/setup/install',{method:'POST',body:JSON.stringify({})});
    if(!r.success) throw new Error(r.error||'启动安装失败');
    if(!r.data.started){ log.textContent='✅ 无需安装'; s.busy=false; s.step=2; renderSetup(); return; }
    const tid=r.data.task_id;
    const poll=async()=>{
      const st=await api2('/api/web/setup/task?id='+tid);
      if(st.success){
        log.textContent=(st.data.logs||[]).join('\n');
        log.scrollTop=log.scrollHeight;
        if(st.data.done){
          s.busy=false;
          const b=document.createElement('button'); b.className='setup-btn';
          if(st.data.success){ b.textContent='下一步 →'; b.onclick=()=>{s.step=2;renderSetup();}; }
          else{ err.classList.remove('hidden'); err.textContent='部分依赖安装失败（'+(st.data.extra.failed||[]).join(', ')+'），可重试或跳过。'; b.textContent='跳过，继续配置 →'; b.onclick=()=>{s.step=2;renderSetup();}; }
          nav.appendChild(b);
          return;
        }
      }
      setTimeout(poll,1200);
    };
    poll();
  }catch(e){ s.busy=false; err.classList.remove('hidden'); err.textContent='安装失败：'+e.message; }
}
async function finishSetup(){
  const s=state.setup; if(s.busy) return; s.busy=true;
  const cfg={ai_api_key:$('setupKey').value.trim(), ai_base_url:$('setupUrl').value.trim(), ai_model:$('setupModel').value.trim()};
  if(s.selModel){ cfg.local_model=s.selModel; }
  if(s.hw && s.hw.grade){ cfg.hardware_grade=s.hw.grade; }
  try{
    const r=await api2('/api/web/setup/config',{method:'POST',body:JSON.stringify({config:cfg})});
    if(r.success){
      if(s.deploy && s.selModel){ api2('/api/web/setup/deploy',{method:'POST',body:JSON.stringify({model:s.selModel})}).catch(()=>{}); }
      hideSetup();
      location.reload();
    }else{ alert('保存配置失败：'+(r.error||'')); s.busy=false; }
  }catch(e){ alert('保存配置失败：'+e.message); s.busy=false; }
}

let botEventSource=null;
function connectBotEvents(){
  if(botEventSource || !window.EventSource) return;
  try{
    botEventSource=new EventSource('/api/web/events');
    botEventSource.onmessage=(e)=>{
      let d; try{ d=JSON.parse(e.data); }catch(err){ return; }
      if(d.type==='qq_user'){ addMsg('user', d.text, 'QQ'); }
      else if(d.type==='qq_ai'){ addMsg('ai', d.text, 'QQ'); }
      else if(d.type==='wx_user'){ addMsg('user', d.text, '微信'); }
      else if(d.type==='wx_ai'){ addMsg('ai', d.text, '微信'); }
      else if(d.type==='task_user'){ addMsg('user', d.text, '定时任务'); }
      else if(d.type==='task_ai'){ addMsg('ai', d.text, '定时任务'); }
      else if(d.type==='device_user'){ addMsg('user', d.text, d.source||'设备'); }
      else if(d.type==='device_chat'){
        let ev=null; try{ ev=JSON.parse(d.text||'{}'); }catch(err){ return; }
        deviceOnEvent(ev);
      }
      else if(d.type==='device_ai'){ addMsg('ai', d.text, d.source||'设备'); }
    };
    botEventSource.onerror=()=>{ /* EventSource 会自动重连 */ };
  }catch(e){ /* 老 WebView 不支持时忽略 */ }
}
async function init(){
  try{
    const [st, ps, cf] = await Promise.all([
      fetch('/api/web/state').then(r=>r.json()),
      fetch('/api/web/personas').then(r=>r.json()),
      fetch('/api/web/config').then(r=>r.json()),
    ]);
    if(st.success){
      state.persona = st.data.persona;
      $('tbModelText').textContent = (st.data.main_model_type==='local' ? '本地·' : '') + st.data.model;
      state.darkThemes = st.data.theme ? [...state.darkThemes] : state.darkThemes;
      applyTheme(st.data.theme || 'darkly');
    }
    if(cf.success){ state.config = cf.data.config; loadApiConfig(); loadQqConfig(); loadSecurityConfig(); loadGeneralTab(); loadModelSelector(); }
    state.funMode = !!state.config.fun_mode_enabled;
    updateFunBtn();
    if(ps.success){
      state.personas = ps.data.personas || [];
      state.persona = ps.data.current || state.persona;
      renderPersonas(); renderThemeGrid(); updatePersonaBar();
    }
    showThinking();
  }catch(e){
    $('tbModelText').textContent = '服务连接失败';
    $('tbModel').classList.remove('ok');
    $('offlineBanner').classList.add('show');
  }
  $('inputHint').textContent = '';
  checkSetup();
  connectBotEvents();
}
function showOffline(msg){
  const b=$('offlineBanner'); if(b){ b.textContent='⚠️ '+(msg||'API 服务连接失败，请确认已启动服务'); b.classList.add('show'); }
}
function showThinking(){ state.showThinking = !!(state.config.show_ai_thinking); }
function updateFunBtn(){
  const b=$('btnFun'); if(!b) return;
  b.textContent = state.funMode ? '🔥 热闹模式：开' : '🔥 热闹模式';
  b.classList.toggle('active', state.funMode);
}
async function toggleFunMode(){
  if(state.generating) return;
  state.funMode=!state.funMode;
  updateFunBtn();
  state.config.fun_mode_enabled=state.funMode;
  await api2('/api/web/config',{method:'POST',body:JSON.stringify({config:{fun_mode_enabled:state.funMode}})});
  $('inputHint').textContent = state.funMode ? '热闹模式：多个人格轮流发言，最多 3 轮' : '';
}

function renderThemeGrid(){
  const grid = $('themeGrid'); grid.innerHTML='';
  ALL_THEMES.forEach(t=>{
    const c=document.createElement('div'); c.className='theme-cell'; c.dataset.t=t; c.textContent=t;
    c.onclick=()=>{ applyTheme(t); saveTheme(t); setThemeMsg('主题已切换为 '+t, false, true); };
    grid.appendChild(c);
  });
  applyTheme(state.theme);
}
function setThemeMsg(t,isErr,isOk){ const m=$('themeMsg'); m.textContent=t; m.className='msg-bar '+(isErr?'err':isOk?'ok':''); }

function renderPersonas(){
  const grid=$('personaGrid'); grid.innerHTML='';
  state.personas.forEach(p=>{
    const c=document.createElement('div'); c.className='persona-cell'+(p.name===state.persona?' active':'');
    c.innerHTML = p.avatar ? `<img src="${p.avatar}" alt="">` : `<div class="no-ava">${p.name[0]}</div>`;
    c.innerHTML += `<div class="pn">${p.name}</div>`;
    c.onclick=async ()=>{
      const r = await fetch('/api/web/persona/switch',{method:'POST',headers:{'Content-Type':'application/json'},
        body:JSON.stringify({name:p.name})}).then(x=>x.json());
      if(r.success){ state.persona=p.name; renderPersonas(); updatePersonaBar(); $('ovPersona').classList.remove('show');
        setPersonaMsg('已切换人格: '+p.name, false, true); }
      else setPersonaMsg(r.error||'切换失败', true);
    };
    grid.appendChild(c);
  });
}
function setPersonaMsg(t,isErr,isOk){ const m=$('personaMsg'); m.textContent=t; m.className='msg-bar '+(isErr?'err':isOk?'ok':''); }

function updatePersonaBar(){
  const bar=$('tbPersona');
  const p = state.personas.find(x=>x.name===state.persona);
  const ava = p && p.avatar ? `<img src="${p.avatar}" alt="">` : `<div class="no-ava">${(state.persona||'T')[0]}</div>`;
  bar.innerHTML = ava + `<span>${state.persona}</span>`;
  updateLogo();
}

// 顶栏/欢迎页 logo 显示当前人格头像，欢迎页标题显示人格名
function updateLogo(){
  const p = state.personas.find(x=>x.name===state.persona);
  const url = p && p.avatar ? p.avatar : '';
  const img = $('logoImg'), wimg = $('welcomeLogoImg');
  const txt = $('logoText'), wtxt = $('welcomeLogoSpan');
  if(img){ if(url){ img.src=url; img.style.display=''; if(txt) txt.style.display='none'; }
           else { img.style.display='none'; if(txt) txt.style.display=''; } }
  if(wimg){ if(url){ wimg.src=url; wimg.style.display=''; if(wtxt) wtxt.style.display='none'; }
            else { wimg.style.display='none'; if(wtxt) wtxt.style.display=''; } }
  const wt = $('welcomeTitle');
  if(wt) wt.textContent = state.persona || 'TGAI';
}

// ═══════════ 配置表单（13 tab） ═══════════
function setCfgMsg2(id,t,isErr,isOk){ const m=$(id); m.textContent=t; m.className='msg-bar '+(isErr?'err':isOk?'ok':''); }

// ① API 设置
function syncThinkingControls(){
  const supported=$('cfg_model_supports_thinking').checked;
  const think=$('cfg_deepseek_thinking');
  think.disabled=!supported;
  if(!supported) think.checked=false;
}
function loadApiConfig(){
  const c=state.config;
  $('cfg_main_model_type').value=c.main_model_type||'cloud';
  $('cfg_ai_api_key').value=c.ai_api_key||'';
  $('cfg_ai_base_url').value=c.ai_base_url||'';
  $('cfg_ai_model').value=c.ai_model||'';
  $('cfg_tool_call_mode').value=c.tool_call_mode||'auto';
  $('cfg_local_model').value=c.local_model||'';
  $('cfg_max_tokens').value=c.max_tokens||8000;
  $('cfg_temperature').value=c.temperature==null?1.0:c.temperature;
  $('cfg_model_supports_thinking').checked=!!c.model_supports_thinking;
  $('cfg_deepseek_thinking').checked=!!c.deepseek_thinking_enabled;
  syncThinkingControls();
  $('cfg_deepseek_effort').value=c.deepseek_reasoning_effort||'high';
  $('cfg_deepseek_ctx').value=String(c.deepseek_context_window||65536);
  $('cfg_multimodal_enabled').checked=!!c.multimodal_enabled;
  $('cfg_multimodal_key').value=c.multimodal_api_key||'';
  $('cfg_multimodal_url').value=c.multimodal_base_url||'';
  $('cfg_multimodal_model').value=c.multimodal_model||'';
  $('cfg_email_smtp').value=c.email_smtp_server||'';
  $('cfg_email_port').value=c.email_port||587;
  $('cfg_email_user').value=c.email_user||'';
  $('cfg_email_pass').value=c.email_password||'';
  $('cfg_google_key').value=c.google_api_key||'';
  $('cfg_google_cse').value=c.google_cse_id||'';
  $('cfg_img_provider').value=c.image_gen_provider||'openai';
  $('cfg_img_key').value=c.image_gen_api_key||'';
  $('cfg_img_url').value=c.image_gen_base_url||'';
  $('cfg_img_model').value=c.image_gen_model||'';
  $('cfg_img_size').value=c.image_gen_size||'1024x1024';
  $('cfg_tts_provider').value=c.video_tts_provider||'edge_tts';
  $('cfg_tts_key').value=c.video_tts_api_key||'';
  $('cfg_tts_url').value=c.video_tts_base_url||'';
  $('cfg_tts_model').value=c.video_tts_model||'';
  $('cfg_tts_voice').value=c.video_tts_voice||'';
  $('cfg_cost_in').value=c.cost_input_per_m==null?1.0:c.cost_input_per_m;
  $('cfg_cost_out').value=c.cost_output_per_m==null?2.0:c.cost_output_per_m;
  $('cfg_cost_cache').value=c.cost_cache_per_m==null?0.02:c.cost_cache_per_m;
  $('cfg_cost_currency').value=c.cost_currency==='USD'?'USD':'CNY';
  $('cfg_cost_total').value=(c.cost_currency==='USD'?'$':'¥')+(c.total_cost_usd==null?0:Number(c.total_cost_usd).toFixed(4));
}
async function saveApiConfig(){
  const body={config:{
    main_model_type:$('cfg_main_model_type').value, ai_api_key:$('cfg_ai_api_key').value,
    ai_base_url:$('cfg_ai_base_url').value, ai_model:$('cfg_ai_model').value,
    tool_call_mode:$('cfg_tool_call_mode').value,
    local_model:$('cfg_local_model').value,
    max_tokens:parseInt($('cfg_max_tokens').value)||8000, temperature:parseFloat($('cfg_temperature').value)||1.0,
    model_supports_thinking:$('cfg_model_supports_thinking').checked,
    deepseek_thinking_enabled:$('cfg_deepseek_thinking').checked,
    deepseek_reasoning_effort:$('cfg_deepseek_effort').value,
    deepseek_context_window:parseInt($('cfg_deepseek_ctx').value)||65536,
    cost_input_per_m:parseFloat($('cfg_cost_in').value)||1.0,
    cost_output_per_m:parseFloat($('cfg_cost_out').value)||2.0,
    cost_cache_per_m:parseFloat($('cfg_cost_cache').value)||0.02,
    cost_currency:$('cfg_cost_currency').value,
    multimodal_enabled:$('cfg_multimodal_enabled').checked, multimodal_api_key:$('cfg_multimodal_key').value,
    multimodal_base_url:$('cfg_multimodal_url').value, multimodal_model:$('cfg_multimodal_model').value,
    email_smtp_server:$('cfg_email_smtp').value, email_port:parseInt($('cfg_email_port').value)||587,
    email_user:$('cfg_email_user').value, email_password:$('cfg_email_pass').value,
    google_api_key:$('cfg_google_key').value, google_cse_id:$('cfg_google_cse').value,
    image_gen_provider:$('cfg_img_provider').value, image_gen_api_key:$('cfg_img_key').value,
    image_gen_base_url:$('cfg_img_url').value, image_gen_model:$('cfg_img_model').value,
    image_gen_size:$('cfg_img_size').value||'1024x1024',
    video_tts_provider:$('cfg_tts_provider').value, video_tts_api_key:$('cfg_tts_key').value,
    video_tts_base_url:$('cfg_tts_url').value, video_tts_model:$('cfg_tts_model').value,
    video_tts_voice:$('cfg_tts_voice').value,
  }};
  const r=await api2('/api/web/config',{method:'POST',body:JSON.stringify(body)});
  if(r.success){ state.config={...state.config,...body.config}; setCfgMsg2('cfgApiMsg','API 设置已保存 ✓',false,true); }
  else setCfgMsg2('cfgApiMsg',r.error||'保存失败',true);
}

// ② 聊天软件对接（QQ / 微信机器人）
function loadChatbotsTab(){
  loadQqConfig();
  loadWechatConfig();
  loadChatbotsStatus();
}
async function loadChatbotsStatus(){
  const r=await api2('/api/web/chatbots/status');
  const d=(r.success&&r.data)||{};
  renderChatbotState('csQq','csQqSub',d.qq, (d.qq&&d.qq.url)||'');
  const wxLabel = d.wechat ? ((d.wechat.backend==='wechatauto'?'微信客户端轮询':'OneBot') +
      (d.wechat.error ? ' · ' + d.wechat.error : (' · 端口 ' + (d.wechat.port||19777)))) : '';
  renderChatbotState('csWechat','csWechatSub',d.wechat, wxLabel);
}
function renderChatbotState(id,subId,st,extra){
  const el=$(id), sub=$(subId); if(!el) return;
  if(!st){ el.textContent='状态未知'; el.className='cs-state off'; if(sub)sub.textContent=''; return; }
  if(st.running){
    if(st.connected){ el.textContent='🟢 已连接'; el.className='cs-state ok'; }
    else { el.textContent='🟢 运行中，等待连接'; el.className='cs-state ok'; }
  }
  else if(st.enabled){ el.textContent='🟡 已启用，未运行'; el.className='cs-state warn'; }
  else { el.textContent='⚪ 未启用'; el.className='cs-state off'; }
  if(sub) sub.textContent = extra||'';
}
async function startWechatServer(){
  const r=await api2('/api/web/chatbots/wechat/start',{method:'POST'});
  if(r.success){ setCfgMsg2('cfgWxMsg','微信机器人已启动（后台初始化中）✓',false,true); loadChatbotsStatus(); }
  else setCfgMsg2('cfgWxMsg',r.error||'启动失败',true);
}
async function stopWechatServer(){
  const r=await api2('/api/web/chatbots/wechat/stop',{method:'POST'});
  if(r.success){ setCfgMsg2('cfgWxMsg','微信机器人已停止',false,true); loadChatbotsStatus(); }
  else setCfgMsg2('cfgWxMsg',r.error||'停止失败',true);
}
function switchChatbot(which){
  document.querySelectorAll('.cb-btn').forEach(b=>b.classList.remove('active'));
  event.currentTarget.classList.add('active');
  $('cbPanel-qq').classList.toggle('hidden', which!=='qq');
  $('cbPanel-wechat').classList.toggle('hidden', which!=='wechat');
}
function loadWechatConfig(){
  const c=state.config;
  $('cfg_wx_enabled').checked=!!c.chat_wechat_enabled;
  $('cfg_wx_backend').value=c.chat_wechat_backend||'wechatauto';
  $('cfg_wx_port').value=c.chat_wechat_port||19777;
  $('cfg_wx_whitelist').value=c.chat_wechat_whitelist||'';
  $('cfg_wx_watch').value=c.chat_wechat_watch_mode||'all';
  $('cfg_wx_triggers').value=Array.isArray(c.chat_wechat_triggers)?c.chat_wechat_triggers.join(','):(c.chat_wechat_triggers||'@TGAI,@机器人,@小助手');
  $('cfg_wx_owner').value=c.chat_wechat_owner_ids||'';
  $('cfg_wx_workflow').checked=c.chat_wechat_show_workflow!==false;
  $('cfg_wx_workflow_full').checked=!!c.chat_wechat_workflow_full;
  $('cfg_wx_private').checked=c.chat_wechat_reply_private!==false;
  $('cfg_wx_group_at').checked=c.chat_wechat_group_at!==false;
}
async function saveWechatConfig(){
  const body={config:{
    chat_wechat_enabled:$('cfg_wx_enabled').checked,
    chat_wechat_backend:$('cfg_wx_backend').value,
    chat_wechat_port:parseInt($('cfg_wx_port').value)||19777,
    chat_wechat_whitelist:$('cfg_wx_whitelist').value.trim(),
    chat_wechat_watch_mode:$('cfg_wx_watch').value,
    chat_wechat_triggers:$('cfg_wx_triggers').value.split(/[,;]/).map(s=>s.trim()).filter(Boolean),
    chat_wechat_owner_ids:$('cfg_wx_owner').value.trim(),
    chat_wechat_show_workflow:$('cfg_wx_workflow').checked,
    chat_wechat_workflow_full:$('cfg_wx_workflow_full').checked,
    chat_wechat_reply_private:$('cfg_wx_private').checked,
    chat_wechat_group_at:$('cfg_wx_group_at').checked,
  }};
  const r=await api2('/api/web/config',{method:'POST',body:JSON.stringify(body)});
  if(r.success){
    state.config={...state.config,...body.config};
    const enabled=$('cfg_wx_enabled').checked;
    await api2('/api/web/chatbots/wechat/stop',{method:'POST'});
    if(enabled) await api2('/api/web/chatbots/wechat/start',{method:'POST'});
    setCfgMsg2('cfgWxMsg', enabled?'微信设置已保存，机器人启动中 ✓':'微信设置已保存，机器人已停止',false,true);
    loadChatbotsStatus();
  }
  else setCfgMsg2('cfgWxMsg',r.error||'保存失败',true);
}

// ② QQ 设置（二级面板表单）
function loadQqConfig(){
  const c=state.config;
  $('cfg_qq_enabled').checked=!!c.qq_enabled;
  $('cfg_qq_ws').value=c.qq_websocket_url||'ws://127.0.0.1:6099';
  $('cfg_qq_uin').value=c.qq_bot_uin||'';
  $('cfg_qq_whitelist').value=c.qq_whitelist||'';
  $('cfg_qq_owner').value=c.qq_owner_id||'';
  $('cfg_qq_workflow').checked=c.qq_show_workflow!==false;
  $('cfg_qq_workflow_full').checked=!!c.qq_workflow_full;
  $('cfg_qq_triggers').value=Array.isArray(c.qq_trigger_words)?c.qq_trigger_words.join(','):(c.qq_trigger_words||'@TGAI,@机器人,@小助手');
  $('cfg_napcat_http').value=c.napcat_http_url||'';
  $('cfg_napcat_token').value=c.napcat_access_token||'';
  $('cfg_gc_enabled').checked=!!c.group_companion_enabled;
  $('cfg_gc_group').value=c.group_companion_group_id||'';
  $('cfg_gc_prob').value=c.group_companion_probability||60;
  $('cfg_gc_voice').checked=!!c.group_companion_voice;
}
async function saveQqConfig(){
  const body={config:{
    qq_enabled:$('cfg_qq_enabled').checked, qq_websocket_url:$('cfg_qq_ws').value,
    qq_bot_uin:$('cfg_qq_uin').value, qq_whitelist:$('cfg_qq_whitelist').value,
    qq_owner_id:$('cfg_qq_owner').value.trim(),
    qq_show_workflow:$('cfg_qq_workflow').checked,
    qq_workflow_full:$('cfg_qq_workflow_full').checked,
    qq_trigger_words:$('cfg_qq_triggers').value.split(/[,;]/).map(s=>s.trim()).filter(Boolean),
    napcat_http_url:$('cfg_napcat_http').value, napcat_access_token:$('cfg_napcat_token').value,
    group_companion_enabled:$('cfg_gc_enabled').checked, group_companion_group_id:$('cfg_gc_group').value,
    group_companion_probability:parseInt($('cfg_gc_prob').value)||60,
    group_companion_voice:$('cfg_gc_voice').checked,
  }};
  const r=await api2('/api/web/config',{method:'POST',body:JSON.stringify(body)});
  if(r.success){
    state.config={...state.config,...body.config};
    const enabled=$('cfg_qq_enabled').checked;
    await api2(enabled?'/api/web/chatbots/qq/start':'/api/web/chatbots/qq/stop',{method:'POST'});
    loadChatbotsStatus();
    setCfgMsg2('cfgQqMsg', enabled?'QQ 设置已保存，机器人启动中 ✓':'QQ 设置已保存，机器人已停止',false,true);
  }
  else setCfgMsg2('cfgQqMsg',r.error||'保存失败',true);
}

async function startQqBot(){
  const r=await api2('/api/web/chatbots/qq/start',{method:'POST'});
  setCfgMsg2('cfgQqMsg', r.success?'QQ 机器人已启动 ✓':'启动失败: '+(r.error||''), !r.success, r.success);
  loadChatbotsStatus();
}
async function stopQqBot(){
  const r=await api2('/api/web/chatbots/qq/stop',{method:'POST'});
  setCfgMsg2('cfgQqMsg', r.success?'QQ 机器人已停止':'停止失败: '+(r.error||''), !r.success, r.success);
  loadChatbotsStatus();
}

// ③ 安全设置
const SEC_TOOLS=[['delete_file','删除文件'],['move_file','移动/重命名文件'],['copy_file','复制文件'],
  ['execute_code','执行代码'],['click','鼠标点击'],['type_text','键盘输入'],['move_mouse','移动鼠标'],
  ['install_python_package','安装 Python 包']];
async function loadSecurityConfig(){
  const c=state.config;
  $('cfg_whitelist_enabled').checked=c.whitelist_enabled!==false;
  $('cfg_browser_safe').checked=c.browser_safe_mode!==false;
  const tc=c.tool_confirmation||{};
  const grid=$('secGrid'); grid.innerHTML='';
  SEC_TOOLS.forEach(([k,label])=>{
    const l=document.createElement('label'); l.className='chk'; l.style.fontSize='12.5px';
    const cb=document.createElement('input'); cb.type='checkbox'; cb.id='sec_'+k; cb.checked=tc[k]!==false;
    l.append(cb,label); grid.appendChild(l);
  });
}
async function saveSecurityConfig(){
  const tc={};
  SEC_TOOLS.forEach(([k])=>{ tc[k]=!!$('sec_'+k).checked; });
  const r=await api2('/api/web/config/tool_confirmation',{method:'POST',body:JSON.stringify({tool_confirmation:tc})});
  if(!r.success){ setCfgMsg2('cfgSecMsg',r.error||'保存失败',true); return; }
  const body={config:{whitelist_enabled:$('cfg_whitelist_enabled').checked,browser_safe_mode:$('cfg_browser_safe').checked}};
  const r2=await api2('/api/web/config',{method:'POST',body:JSON.stringify(body)});
  if(r2.success){ state.config={...state.config,...body.config}; setCfgMsg2('cfgSecMsg','安全设置已保存 ✓',false,true); }
  else setCfgMsg2('cfgSecMsg',r2.error||'保存失败',true);
}

// ⑦ 人格管理
async function loadPersonaTab(){
  const box=$('personaList');
  const r=await api2('/api/web/personas');
  const list=(r.success&&r.data.personas)||[];
  if(!list.length){ box.innerHTML='<div class="item-card" style="text-align:center;color:var(--muted)">无人格</div>'; return; }
  box.innerHTML=list.map(p=>{
    const act=p.name===state.persona?' active':'';
    const ava=p.avatar?`<img src="${p.avatar}" alt="">`:`<div class="no-ava">${p.name[0]}</div>`;
    return `<div class="persona-cell${act}" data-p="${p.name}" onclick="selectPersona('${p.name}')">${ava}<div class="pn">${p.name}</div></div>`;
  }).join('');
  const cur=list.find(p=>p.name===state.persona);
  $('personaPrompt').value = cur ? (cur.prompt||'') : '';
}
function selectPersona(name){
  const p=state.personas.find(x=>x.name===name);
  if(p){ $('personaPrompt').value=p.prompt||''; }
  document.querySelectorAll('#personaList .persona-cell').forEach(c=>c.classList.toggle('active',c.dataset.p===name));
}
async function applyPersona(){
  const name=document.querySelector('#personaList .persona-cell.active');
  const pname = name ? name.dataset.p : state.persona;
  if(!pname){ setCfgMsg2('personaMsg2','请先选择人格',true); return; }
  const prompt=$('personaPrompt').value;
  const r=await api2('/api/web/persona/switch',{method:'POST',body:JSON.stringify({name:pname,prompt})});
  if(r.success){
    state.persona=pname;
    const p=state.personas.find(x=>x.name===pname);
    if(p) p.prompt=prompt;
    updatePersonaBar(); renderPersonas();
    setCfgMsg2('personaMsg2','已应用人格与提示词: '+pname+' ✓',false,true);
  }
  else setCfgMsg2('personaMsg2',r.error||'切换失败',true);
}
async function openPersonaFolder(){
  const r=await api2('/api/web/open_folder',{method:'POST',body:JSON.stringify({path:'./AI人格'})});
  if(!r.success) setCfgMsg2('personaMsg2',r.error||'打开失败',true);
}

// ⑧ 通用设置
function loadGeneralTab(){
  const c=state.config;
  $('cfg_debug_mode').checked=!!c.debug_mode;
  $('cfg_show_ai_thinking').checked=c.show_ai_thinking!==false;
  $('cfg_auto_backup').checked=!!c.auto_backup_short_term;
  $('cfg_owner_address').value=c.owner_address||'';
  $('cfg_fun_combined').checked=c.fun_mode_combined!==false;
  $('cfg_browser_headful').checked=!!c.browser_headful;
  $('cfg_inspector_enabled').checked=!!c.inspector_enabled;
  $('cfg_inspector_interval').value=c.inspector_interval||3600;
  $('cfg_inspector_delay').value=c.inspector_startup_delay==null?600:c.inspector_startup_delay;
  $('cfg_inspector_qq').checked=!!c.inspector_allow_qq;
  if(c.inspector_startup_delay==null) c.inspector_startup_delay=600;
  if(c.inspector_allow_qq==null) c.inspector_allow_qq=false;
  $('memPersonaTag').textContent='（当前：'+state.persona+'）';
  loadMemInfo();
}
async function loadMemInfo(){
  const box=$('memInfoBox');
  if(!box) return;
  box.innerHTML='加载中…';
  const r=await api2('/api/web/memory/info?persona='+encodeURIComponent(state.persona));
  if(!r.success){ box.textContent='查询失败: '+(r.error||''); return; }
  const d=r.data;
  const sizeTxt=s=>s>=1048576?(s/1048576).toFixed(1)+'MB':s>=1024?(s/1024).toFixed(1)+'KB':s+'B';
  box.innerHTML=`📁 记忆目录: <b>${d.memory_dir}</b><br>
    🎭 人格: <b>${d.persona}</b><br>`+
    d.files.map(f=>`📄 ${f.name}（${sizeTxt(f.size)}）`).join('<br>')+
    `<br><span style="color:var(--danger)">操作均为「${d.persona}」人格的文件</span>`;
}
async function openMemFile(fileKey){
  const r=await api2('/api/web/memory/open',{method:'POST',body:JSON.stringify({persona:state.persona,file:fileKey})});
  setCfgMsg2('genMsg', r.success?'已打开文件 ✓':'失败: '+(r.error||''), !r.success, r.success);
}
async function clearShortMem(){
  const btn=$('clearShortBtn');
  if(!btn.dataset.arm){
    btn.dataset.arm='1'; btn.dataset.orig=btn.textContent; btn.textContent='⚠️ 再次点击确认清空';
    setCfgMsg2('genMsg','再次点击「清空短期记忆」确认（3秒后自动取消）',false,false);
    setTimeout(()=>{ if(btn.dataset.arm==='1'){ delete btn.dataset.arm; btn.textContent=btn.dataset.orig; } },3000);
    return;
  }
  delete btn.dataset.arm; btn.textContent=btn.dataset.orig;
  const r=await api2('/api/web/memory/clear_short',{method:'POST',body:JSON.stringify({persona:state.persona})});
  setCfgMsg2('genMsg', r.success?'短期记忆已清空 ✓':'失败: '+(r.error||''), !r.success, r.success);
}
async function runTool(tool,label){
  setCfgMsg2('genMsg', (label||tool)+' 正在执行…',false,false);
  const r=await api2('/api/tools/execute',{method:'POST',body:JSON.stringify({tool,tool_input:{}})});
  if(!r.success){ setCfgMsg2('genMsg',(label||tool)+' 失败: '+(r.error||''),true); return; }
  let out=r.data&&r.data.result;
  if(typeof out!=='string'){ try{ out=JSON.stringify(out,null,2); }catch(e){ out=String(out); } }
  setCfgMsg2('genMsg',(label||tool)+' 完成：\n'+String(out||'').slice(0,3000),false,true);
}
async function exportConfig(){
  const r=await api2('/api/web/config/export');
  if(!r.success){ setCfgMsg2('genMsg','导出失败',true); return; }
  const blob=new Blob([JSON.stringify(r.data.config,null,2)],{type:'application/json'});
  const a=document.createElement('a'); a.href=URL.createObjectURL(blob);
  a.download='tg_helper_config_'+new Date().toISOString().slice(0,10)+'.json'; a.click();
  setCfgMsg2('genMsg','配置已导出 ✓',false,true);
}
async function importConfig(){
  const input=document.createElement('input'); input.type='file'; input.accept='.json';
  input.onchange=async ()=>{
    const f=input.files[0]; if(!f)return;
    try{
      const txt=await f.text(); const cfg=JSON.parse(txt);
      const r=await api2('/api/web/config/import',{method:'POST',body:JSON.stringify({config:cfg})});
      setCfgMsg2('genMsg', r.success?'配置已导入（重启后完全生效）✓':'导入失败: '+(r.error||''), !r.success, r.success);
    }catch(e){ setCfgMsg2('genMsg','配置文件格式错误',true); }
  };
  input.click();
}
async function resetConfig(){
  const btn=$('resetCfgBtn');
  if(!btn.dataset.arm){
    btn.dataset.arm='1'; btn.dataset.orig=btn.textContent; btn.textContent='⚠️ 再次点击确认重置';
    setCfgMsg2('genMsg','再次点击「重置配置」确认删除全部配置（3秒后自动取消）',false,false);
    setTimeout(()=>{ if(btn.dataset.arm==='1'){ delete btn.dataset.arm; btn.textContent=btn.dataset.orig; } },3000);
    return;
  }
  delete btn.dataset.arm; btn.textContent=btn.dataset.orig;
  const r=await api2('/api/web/config/reset',{method:'POST'});
  setCfgMsg2('genMsg', r.success?'配置已重置（请重启程序）✓':'失败: '+(r.error||''), !r.success, r.success);
}

// ⑩ 模型选择
function loadModelSelector(){
  const c=state.config;
  document.querySelectorAll('input[name=main_type]').forEach(r=>{ r.checked=(r.value===(c.main_model_type||'cloud')); });
}
async function saveModelSelector(){
  const main=document.querySelector('input[name=main_type]:checked');
  const body={config:{main_model_type:main?main.value:'cloud'}};
  const r=await api2('/api/web/config',{method:'POST',body:JSON.stringify(body)});
  if(r.success){ state.config={...state.config,...body.config}; setCfgMsg2('msMsg','模型选择已保存（下一轮对话生效）✓',false,true); }
  else setCfgMsg2('msMsg',r.error||'保存失败',true);
}

// ═══════════ 聊天 ═══════════
function addMsg(role, text, source){
  $('welcome').classList.add('hidden');
  const wrap=document.createElement('div'); wrap.className='msg '+role;
  const ava=document.createElement('div'); ava.className='ava';
  if(role==='ai'){
    const p=state.personas.find(x=>x.name===state.persona);
    ava.innerHTML = p&&p.avatar ? `<img src="${p.avatar}" alt="">` : (state.persona||'AI')[0];
  }else{
    // 用户头像：优先系统账户头像，加载失败回退"我"
    ava.innerHTML='<img src="/api/web/user/avatar" alt="" onerror="this.onerror=null;this.style.display=\'none\';this.parentElement.textContent=\'我\';">';
  }
  const col=document.createElement('div'); col.className='msg-col';
  const bub=document.createElement('div'); bub.className='bubble'+(role==='user'?' user-bub':''); bub.textContent=text;
  let thinkBox=null, toolLog=null, imgLog=null;
  if(role==='ai'){
    // 思考区（独立容器，默认收纳折叠；点击展开后内部滚动 + 可拖拽调高度）
    thinkBox=document.createElement('div'); thinkBox.className='think-box collapsed hidden';
    thinkBox.innerHTML=`<div class="think-head" onclick="toggleThink(this)"><span>💭 思考过程</span><span class="think-arrow">▾</span></div>
      <div class="think-body"></div>`;
    // 工具调用日志区（AI 气泡下方）
    toolLog=document.createElement('div'); toolLog.className='tool-log hidden';
    // 图片展示区
    imgLog=document.createElement('div'); imgLog.className='img-log hidden';
    col.append(thinkBox, toolLog, imgLog);
  }
  if(source){
    const tag=document.createElement('div'); tag.className='msg-source';
    tag.textContent = source; col.appendChild(tag);
  }
  col.appendChild(bub);
  wrap.append(ava, col);
  $('chatInner').appendChild(wrap);
  scrollBottom();
  return {wrap, bub, thinkBox, toolLog, imgLog};
}
function addMsgImage(m, d){
  if(!m || !m.imgLog) return;
  const log=m.imgLog;
  log.classList.remove('hidden');
  const card=document.createElement('div'); card.className='img-card';
  const cap=document.createElement('div'); cap.className='img-cap'; cap.textContent='📷 '+(d.caption||'图片');
  if(d.token){
    const img=document.createElement('img');
    img.src='/api/web/image/'+d.token;
    img.alt=d.caption||'图片';
    img.title='点击在文件管理器中打开';
    img.onclick=()=>openImage(d.path||'');
    img.onerror=()=>imgMissing(img);
    card.append(cap, img);
  }else{
    // token 为空 = 图片文件不存在，显示占位符（不可点击）
    const ph=document.createElement('div'); ph.className='img-missing';
    ph.textContent='🖼️ 图片不存在（'+ (d.caption||'') +'）';
    card.append(cap, ph);
  }
  log.appendChild(card);
  scrollBottom();
}
function imgMissing(el){
  const card=el.parentNode;
  if(!card) return;
  el.remove();
  const ph=document.createElement('div'); ph.className='img-missing';
  ph.textContent='🖼️ 图片不存在（可能已被删除）';
  card.appendChild(ph);
}
async function openImage(path){
  if(!path) return;
  const r=await api2('/api/web/open_file',{method:'POST',body:JSON.stringify({path})});
  if(!r.success) addSys('⚠️ '+(r.error||'无法打开文件'));
}
function toggleThink(headEl){
  const box=headEl.closest('.think-box');
  box.classList.toggle('collapsed');
}
function addSys(text){
  $('welcome').classList.add('hidden');
  const w=document.createElement('div'); w.className='sys-msg';
  const p=document.createElement('div'); p.className='pill'; p.textContent=text;
  w.appendChild(p); $('chatInner').appendChild(w); scrollBottom(); return w;
}
function scrollBottom(){ $('chat').scrollTop = $('chat').scrollHeight; }

function clearChat(){
  if(state.generating) return;
  state.subCards={};
  $('chatInner').innerHTML = `
    <div class="welcome" id="welcome">
      <div class="w-logo"><img id="welcomeLogoImg" src="" alt="" onerror="this.style.display='none'"><span id="welcomeLogoSpan">TG</span></div>
      <h1 id="welcomeTitle">TGAI</h1>
      <p>你好世界！有什么可以帮你吗！</p>
    </div>`;
  updateLogo();
}

// ===== 聊天流式渲染（输入框发送 与 台灯/眼镜消息 共用同一套处理）=====
window.__deviceStream = false;
window.__deviceQueue = window.__deviceQueue || [];
function streamBegin(){
  state.generating=true; window.__genAt=Date.now();
  const sb=$('sendBtn'); if(sb){ sb.textContent='■'; sb.classList.add('stop'); }
  state.curMsg=addMsg('ai','');
  state._cursor=null;
}
function streamCursor(){
  if(!state._cursor){ state._cursor=document.createElement('span'); state._cursor.className='cursor'; state.curMsg.bub.appendChild(state._cursor); }
}
function streamApply(ev){
  if(!ev) return;
  if(ev.type==='msg'){
    // 每轮完整输出 = 一个新的 AI 气泡（agent 一轮一次完整文本）
    if(state._cursor){ state._cursor.remove(); state._cursor=null; }
    if(state.curMsg._hasText){ state.curMsg = addMsg('ai',''); }
    state.curMsg._hasText = true;
    state.curMsg.bub.innerHTML = renderMD(ev.text||'');
    scrollBottom();
  }else if(ev.type==='sys'){ handleSys(ev.text||''); }
  else if(ev.type==='image'){ addMsgImage(state.curMsg, ev.text||{}); }
  else if(ev.type==='sub'){ handleSub(ev.text||{}); }
  else if(ev.type==='todo'){ handleTodo(ev.text||{}); }
  else if(ev.type==='ask'){ handleAsk(ev.text||{}); }
  else if(ev.type==='confirm'){ handleConfirm(ev.text||{}); }
  else if(ev.type==='error'){
    if(state._cursor){ state._cursor.remove(); state._cursor=null; }
    addSys('⚠️ '+(ev.text||'错误'));
    if(state.curMsg && state.curMsg.bub){ state.curMsg.bub.textContent=(state.curMsg.bub.textContent||'')+'\n[错误] '+(ev.text||''); }
  }else if(ev.type==='done'){
    if(state._cursor){ state._cursor.remove(); state._cursor=null; }
    const dp=ev.text&&ev.text.persona;
    if(dp && dp!==state.persona){
      state.persona=dp;
      updatePersonaBar(); renderPersonas();
    }
  }
}
function streamEnd(){
  if(state._cursor){ state._cursor.remove(); state._cursor=null; }
  state.generating=false; state.curMsg=null;
  const sb=$('sendBtn'); if(sb){ sb.textContent='➤'; sb.classList.remove('stop'); }
  const cc=$('confirmCard'); if(cc) cc.remove();
  // 输入框这轮结束后，把排队中的台灯/眼镜消息接着播放
  if(window.__deviceQueue && window.__deviceQueue.length && !window.__deviceStream){
    setTimeout(deviceDrainQueue, 60);
  }
}
// 台灯/眼镜消息的流式事件（与输入框的 SSE 事件同构）
function deviceOnEvent(ev){
  if(!ev) return;
  if(window.__deviceStream){
    streamApply(ev);
    if(ev.type==='done'){ window.__deviceStream=false; streamEnd(); }
    return;
  }
  window.__deviceQueue.push(ev);
  deviceDrainQueue();
}
function deviceDrainQueue(){
  if(state.generating || window.__deviceStream || !window.__deviceQueue.length) return;
  window.__deviceStream=true; streamBegin(); streamCursor();
  while(window.__deviceQueue.length){
    const ev=window.__deviceQueue.shift();
    streamApply(ev);
    if(ev.type==='done'){ window.__deviceStream=false; streamEnd(); return; }
  }
}

async function send(source){
  const text=$('input').value.trim();
  if(!text || state.generating || window.__deviceStream) return;
  $('input').value=''; $('input').style.height='auto';
  addMsg('user', text, source);
  streamBegin();
  try{
    const resp = await fetch('/api/web/chat/stream',{
      method:'POST', headers:{'Content-Type':'application/json'},
      body: JSON.stringify({prompt:text, fun_mode:state.funMode}),
    });
    if(!resp.ok || !resp.body){ addSys('⚠️ 请求失败: '+(resp.status||'网络错误')); return; }
    const reader=resp.body.getReader(); const dec=new TextDecoder('utf-8');
    let buf='';
    streamCursor();
    while(true){
      const {done,value}=await reader.read(); window.__genAt=Date.now();
      if(done) break;
      buf+=dec.decode(value,{stream:true});
      const lines=buf.split('\n'); buf=lines.pop();
      for(const line of lines){
        const s=line.trim();
        if(!s.startsWith('data: ')) continue;
        let ev; try{ ev=JSON.parse(s.slice(6)); }catch(e){ continue; }
        streamApply(ev);
      }
    }
  }catch(e){
    if(state._cursor){ state._cursor.remove(); state._cursor=null; }
    addSys('⚠️ 连接中断: '+(e.message||e));
  }finally{
    streamEnd();
  }
}

// 危险操作确认卡片
function handleConfirm(d){
  if(!d || !d.token) return;
  let card=$('confirmCard');
  if(card) card.remove();
  card=document.createElement('div');
  card.id='confirmCard'; card.className='confirm-card';
  card.innerHTML='<div class="confirm-title">⚠️ 危险操作确认</div>'+
    '<div class="confirm-msg">'+escapeHtml(d.message||'')+'</div>'+
    '<div class="confirm-actions"><button class="mini-btn danger" data-no="1">拒绝</button>'+
    '<button class="mini-btn primary" data-ok="1">允许</button></div>';
  card.querySelector('[data-ok]').onclick=()=>answerConfirm(d.token,true,card);
  card.querySelector('[data-no]').onclick=()=>answerConfirm(d.token,false,card);
  $('chatInner').appendChild(card);
  scrollBottom();
}
async function answerConfirm(token,approved,card){
  try{ await api2('/api/web/confirm/answer',{method:'POST',body:JSON.stringify({token,approved})}); }
  catch(e){}
  if(card) card.remove();
}

// 任务清单卡片（todo）：复用同一个 #todoCard 容器实时更新，不堆叠
function handleTodo(d){
  const list=(d&&d.list)||[];
  if(!list.length) return;
  let card=$('todoCard');
  if(!card){
    card=document.createElement('div'); card.id='todoCard'; card.className='todo-card';
    $('chatInner').appendChild(card);
  }
  card.innerHTML='<div class="todo-title">📋 任务清单</div>'+
    list.map(t=>{
      const done=(t.status==='done');
      return '<div class="todo-item'+(done?' done':'')+'"><span class="todo-ic">'+(done?'✅':'⬜')+'</span><span class="todo-tx">'+escapeHtml(t.content||'')+'</span></div>';
    }).join('');
  scrollBottom();
}

// 系统消息分发（对齐 PyQt 版逻辑）
// 思考渲染：增量追加 + 60ms 合并渲染 + 超长截断保护
// （agent 现在按增量推送思考，避免全量大文本反复传输；这里也避免整体替换巨型文本导致卡顿）
const THINK_MAX=20000, THINK_KEEP=8000;   // 思考缓冲上限 / DOM 保留的最近字符数
function thinkSchedule(m){
  if(m._thinkT) return;
  m._thinkT=setTimeout(()=>{ m._thinkT=null; thinkRender(m); }, 60);
}
function thinkRender(m){
  const box=m.thinkBox, body=box.querySelector('.think-body');
  const buf=m.thinkBuf||'';
  if(m._shownLen===undefined) m._shownLen=0;
  if(!m._expanded && buf.length>THINK_MAX){
    // 超长保护：DOM 只保留最近 THINK_KEEP 字符；完整内容保留在 m.thinkBuf，可点击展开全部
    const start=buf.length-THINK_KEEP;
    if(m._shownLen<start){           // 显示窗口需要右移 → 重建尾部（一次性替换，之后仍增量）
      body.innerHTML='';
      m._shownLen=start;
    }
    if(!m._omitEl){
      const om=document.createElement('div'); om.className='think-omitted';
      om.onclick=()=>{
        const full=m.thinkBuf||'';
        body.innerHTML='';
        body.appendChild(document.createTextNode(full));  // 用户主动查看完整思考
        m._shownLen=full.length;
        if(m._omitEl){ m._omitEl.remove(); m._omitEl=null; }
        m._expanded=true;
        body.scrollTop=body.scrollHeight;
      };
      m._omitEl=om;
    }
    m._omitEl.textContent='▲ 更早的思考已省略（共'+(buf.length-THINK_KEEP)+'字），点击展开全部';
    if(m._omitEl.parentNode!==body) body.insertBefore(m._omitEl, body.firstChild);
    if(m._shownLen<buf.length){
      body.appendChild(document.createTextNode(buf.slice(m._shownLen)));
      m._shownLen=buf.length;
    }
  }else{
    if(m._shownLen<buf.length){      // 增量追加：只插入新出现的文本，避免整体替换大文本
      body.appendChild(document.createTextNode(buf.slice(m._shownLen)));
      m._shownLen=buf.length;
    }
  }
  // 智能滚动：未折叠且用户停留在底部时自动跟随最新；用户上拉查看历史则保持位置
  if(!box.classList.contains('collapsed')){
    const stick=(body.scrollHeight-body.scrollTop-body.clientHeight<24);
    if(stick) body.scrollTop=body.scrollHeight;
  }
}
function handleSys(t){
  // 每轮 LLM 调用前清除思考标记；若上一轮已有回复则新开一个 AI 气泡
  if(t==='[CLEAR_THINK_MARKERS]'){
    if(state.curMsg && state.curMsg._hasText){
      state.curMsg = addMsg('ai','');
    }
    return;
  }
  // 流式思考（增量）/ 一次性思考 → 统一走增量追加 + 节流渲染
  const sm=t.match(/\[THINK_STREAM\]([\s\S]*?)\[\/THINK_STREAM\]/);
  const tm=t.match(/\[THINK\]([\s\S]*?)\[\/THINK\]/);
  const thinkText = sm ? sm[1] : (tm ? tm[1] : null);
  if(thinkText !== null){
    if(!state.showThinking) return;
    const m=state.curMsg;
    if(m && m.thinkBox){
      m.thinkBox.classList.remove('hidden');
      m.thinkBuf=(m.thinkBuf||'')+thinkText;
      thinkSchedule(m);
    }
    return;
  }
  // 正文流式（打字机效果）：更新当前 AI 气泡正文
  const mm=t.match(/\[MSG_STREAM\]([\s\S]*?)\[\/MSG_STREAM\]/);
  if(mm){
    if(state.curMsg && state.curMsg.bub){
      state.curMsg.bub.textContent = mm[1];  // 流式期间用纯文本（避免未闭合 MD 闪烁），完成后由 msg 事件渲染
      scrollBottom();
    }
    return;
  }
  // 工具调用：调试开启显示完整日志，否则只显示工具名
  if(t.startsWith('[工具调用]') || t.startsWith('[工具]') || t.startsWith('🔧')){
    const name=(t.match(/工具调用\]?\s*([^\s→]+)/)||[])[1] || t.replace(/[\[\]]/g,'').slice(0,20);
    if(state.curMsg && state.curMsg.toolLog){
      const tl=state.curMsg.toolLog;
      tl.classList.remove('hidden');
      const item=document.createElement('div'); item.className='tl-item';
      if(state.config.debug_mode){ item.textContent='🔧 '+t; }
      else{ item.textContent='🔧 '+name; }
      tl.appendChild(item);
      scrollBottom();
    }else{
      addSys('🔧 '+name);
    }
    return;
  }
  // 其他系统消息（灰色胶囊）
  addSys(t);
}

// ═══════════ 子Agent（兵）多级嵌套展示 ═══════════
// state.subCards: id -> {card, body}
function handleSub(d){
  const {agent, id, parent, kind, text}=d||{};
  if(!id) return;
  if(kind==='start'){
    const card=document.createElement('div');
    card.className='sub-card'; card.dataset.id=id;
    const head=document.createElement('div');
    head.className='sub-head';
    const dot=document.createElement('span'); dot.className='sub-dot';
    const name=document.createElement('span'); name.className='sub-name';
    name.textContent='🧩 '+agent;
    const status=document.createElement('span'); status.className='sub-status';
    status.textContent='运行中…';
    head.append(dot, name, status);
    const body=document.createElement('div');
    body.className='sub-body';
    card.append(head, body);
    if(parent && state.subCards[parent]){
      state.subCards[parent].body.appendChild(card);
    }else{
      $('chatInner').appendChild(card);
    }
    state.subCards[id]={card, body};
    scrollBottom();
  }else if(kind==='done'){
    const sc=state.subCards[id];
    if(sc){
      const st=sc.card.querySelector('.sub-status');
      if(st) st.textContent='✅ 完成';
      sc.card.classList.add('done');
      const em=sc.card.querySelector('.sub-error');
      if(em) em.remove();
    }
    scrollBottom();
  }else if(state.subCards[id]){
    appendSubContent(state.subCards[id].body, kind, text);
    scrollBottom();
  }
}
function appendSubContent(body, kind, text){
  if(!text) return;
  if(kind==='msg'){
    const m=document.createElement('div'); m.className='sub-msg';
    m.innerHTML=renderMD(text);
    body.appendChild(m);
  }else if(kind==='sys'){
    const t=String(text);
    if(t==='[CLEAR_THINK_MARKERS]') return;
    const sm=t.match(/\[THINK_STREAM\]([\s\S]*?)\[\/THINK_STREAM\]/);
    const tm=t.match(/\[THINK\]([\s\S]*?)\[\/THINK\]/);
    const thinkText=sm?sm[1]:(tm?tm[1]:null);
    if(thinkText!==null){
      // 流式思考（增量）：复用最后一个思考块，增量追加 + 60ms 合并（避免整体替换/每chunk新建）
      let b=body.querySelector('.sub-think:last-child');
      if(!b){ b=document.createElement('div'); b.className='sub-think'; b.textContent='💭 '; body.appendChild(b); }
      b._buf=(b._buf||'')+thinkText;
      if(!b._t){
        b._t=setTimeout(()=>{
          b._t=null;
          const buf=b._buf||'', shown=b._shownLen|0;
          if(buf.length>shown){
            b.appendChild(document.createTextNode(buf.slice(shown)));
            b._shownLen=buf.length;
          }
        },60);
      }
    }else if(t.startsWith('[工具调用]')||t.startsWith('[工具]')||t.startsWith('🔧')){
      const name=(t.match(/工具调用\]?\s*([^\s→]+)/)||[])[1] || t.replace(/[\[\]]/g,'').slice(0,20);
      const b=document.createElement('div'); b.className='sub-tool';
      b.textContent='🔧 '+name;
      body.appendChild(b);
    }else{
      const b=document.createElement('div'); b.className='sub-sys';
      b.textContent=t;
      body.appendChild(b);
    }
  }else{
    const b=document.createElement('div'); b.className='sub-msg';
    b.textContent=String(text);
    body.appendChild(b);
  }
}
function clearSubCards(){ state.subCards={}; }

// ═══════════ 提问表单（ask_user 单选/多选/补充/额外要求） ═══════════
function handleAsk(d){
  if(!d || !d.id) return;
  const card=document.createElement('div');
  card.className='ask-card'; card.dataset.id=d.id;
  const q=document.createElement('div'); q.className='ask-q'; q.textContent='❓ '+d.question;
  card.appendChild(q);
  if(d.options && d.options.length){
    const optsBox=document.createElement('div'); optsBox.className='ask-opts';
    d.options.forEach(o=>{
      const label=document.createElement('label'); label.className='ask-opt';
      const inp=document.createElement('input');
      inp.type=d.allow_multiple?'checkbox':'radio';
      inp.name='ask_'+d.id; inp.value=o;
      label.append(inp, document.createTextNode(' '+o));
      optsBox.appendChild(label);
    });
    card.appendChild(optsBox);
  }
  const textBox=document.createElement('textarea');
  textBox.className='ask-text'; textBox.placeholder='补充说明（可选）';
  if(!d.allow_text){ textBox.style.display='none'; }
  const extraBox=document.createElement('textarea');
  extraBox.className='ask-extra'; extraBox.placeholder='额外要求（可选，最后一刻想加什么告诉AI）';
  const btns=document.createElement('div'); btns.className='ask-btns';
  const ok=document.createElement('button'); ok.className='ask-ok'; ok.textContent='✅ 确认';
  const cancel=document.createElement('button'); cancel.className='ask-cancel'; cancel.textContent='取消';
  btns.append(cancel, ok);
  card.append(textBox, extraBox, btns);
  $('chatInner').appendChild(card);
  scrollBottom();
  state.askCards=d.id;
  ok.onclick=()=>submitAsk(d.id, card);
  cancel.onclick=()=>{ card.remove(); state.askCards=null; };
}
function submitAsk(id, card){
  const answers=[...card.querySelectorAll('input:checked')].map(i=>i.value);
  const text=card.querySelector('.ask-text').value;
  const extra=card.querySelector('.ask-extra').value;
  fetch('/api/web/ask/answer',{method:'POST',headers:{'Content-Type':'application/json'},
    body:JSON.stringify({id, answers, text, extra})})
  .then(r=>r.json()).then(r=>{
    const btns=card.querySelector('.ask-btns');
    if(r.success){
      btns.innerHTML='<span class="ask-done">✅ 已提交，AI 继续处理中…</span>';
      card.classList.add('answered');
      card.querySelector('.ask-text').disabled=true;
      card.querySelector('.ask-extra').disabled=true;
      card.querySelectorAll('.ask-opt input').forEach(i=>i.disabled=true);
      state.askCards=null;
    }else{
      btns.innerHTML='<span class="ask-err">提交失败：'+(r.error||'请重试')+'</span>';
    }
  }).catch(()=>{ card.querySelector('.ask-btns').innerHTML='<span class="ask-err">网络错误，请重试</span>'; });
}

// ═══════════ Markdown 渲染（轻量内联，离线可用） ═══════════
function escapeHtml(s){
  return String(s).replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;').replace(/"/g,'&quot;');
}
function mdInline(s){
  // 行内语法：代码 > 粗体 > 斜体 > 删除线 > 链接
  return escapeHtml(s)
    .replace(/`([^`\n]+)`/g,'<code>$1</code>')
    .replace(/\*\*([^*\n]+)\*\*/g,'<strong>$1</strong>')
    .replace(/\*([^*\n]+)\*/g,'<em>$1</em>')
    .replace(/~~([^~\n]+)~~/g,'<del>$1</del>')
    .replace(/\[([^\]]+)\]\((https?:[^)\s]+)\)/g,'<a href="$2" target="_blank" rel="noopener">$1</a>');
}
function renderMD(text){
  if(!text) return '';
  // 1) 保护代码块（不被后续段落/行内规则破坏）
  const blocks=[];
  let t=String(text).replace(/```(\w*)\n?([\s\S]*?)```/g,function(m,lang,code){
    blocks.push({lang:lang||'', code:code.replace(/\n$/,'')});
    return '\u0000B'+(blocks.length-1)+'\u0000';
  });
  // 2) 逐行组装（标题/列表/引用/分隔线/表格/段落）
  const lines=t.split('\n');
  let html='', list=null, tableRows=[], inTable=false;
  const flushList=()=>{ if(list){ html+='</'+list+'>'; list=null; } };
  const flushTable=()=>{ if(inTable){ html+='<table><tbody>'+tableRows.join('')+'</tbody></table>'; inTable=false; tableRows=[]; } };
  const isTableRow=ln=>/^\s*\|.*\|\s*$/.test(ln)&&ln.trim().startsWith('|');
  for(let i=0;i<lines.length;i++){
    const line=lines[i].replace(/\r$/,'');
    const trimmed=line.trim();
    if(!trimmed){ flushList(); flushTable(); continue; }
    // 表格
    if(isTableRow(line)){
      flushList();
      const cells=line.split('|').slice(1,-1).map(c=>c.trim());
      if(/^[-: ]+$/.test(cells.join(''))&&tableRows.length===1){ inTable=true; continue; } // 分隔行
      if(inTable||cells.length>0){
        inTable=true;
        tableRows.push('<tr>'+cells.map(c=>'<td>'+mdInline(c)+'</td>').join('')+'</tr>');
        continue;
      }
    }else{ flushTable(); }
    // 标题
    const h=trimmed.match(/^(#{1,6})\s+(.*)$/);
    if(h){ flushList(); flushTable(); const n=h[1].length; html+='<h'+n+'>'+mdInline(h[2])+'</h'+n+'>'; continue; }
    // 引用
    if(trimmed.startsWith('>')){
      flushList(); flushTable();
      html+='<blockquote>'+mdInline(trimmed.replace(/^>\s?/,''))+'</blockquote>';
      continue;
    }
    // 分隔线
    if(/^(-{3,}|\*{3,}|_{3,})$/.test(trimmed)){ flushList(); flushTable(); html+='<hr>'; continue; }
    // 无序列表
    const ul=trimmed.match(/^[-*+]\s+(.*)$/);
    if(ul){ flushTable(); if(list!=='ul'){ flushList(); html+='<ul>'; list='ul'; } html+='<li>'+mdInline(ul[1])+'</li>'; continue; }
    // 有序列表
    const ol=trimmed.match(/^\d+[.)]\s+(.*)$/);
    if(ol){ flushTable(); if(list!=='ol'){ flushList(); html+='<ol>'; list='ol'; } html+='<li>'+mdInline(ol[1])+'</li>'; continue; }
    // 普通段落
    flushList(); flushTable();
    html+='<p>'+mdInline(line)+'</p>';
  }
  flushList(); flushTable();
  // 3) 恢复代码块
  html=html.replace(/\u0000B(\d+)\u0000/g,function(m,i){
    const b=blocks[+i];
    return '<pre><code'+(b.lang?' class="lang-'+b.lang+'"':'')+'>'+b.code+'</code></pre>';
  });
  return html;
}

// ═══════════ 事件绑定 ═══════════
const input=$('input'), sendBtn=$('sendBtn');
input.addEventListener('keydown',e=>{
  // 中文输入法选词时按 Enter 不应直接发送
  if(e.isComposing || e.keyCode===229) return;
  if(e.key==='Enter'&&!e.shiftKey){e.preventDefault();send();}
});
sendBtn.addEventListener('click',()=>{ state.generating ? stopGenerate() : send(); });
input.addEventListener('input',()=>{ input.style.height='auto'; input.style.height=Math.min(input.scrollHeight,140)+'px'; });

async function stopGenerate(){
  try{ await fetch('/api/web/chat/stop',{method:'POST'}); }catch(e){}
  sendBtn.textContent='➤'; sendBtn.classList.remove('stop');
}

$('btnClear').addEventListener('click', clearChat);
$('btnHome').addEventListener('click', ()=>{ location.href='/web/tghome.html'; });
$('btnFun').addEventListener('click', toggleFunMode);
$('btnTheme').addEventListener('click', ()=>{ $('ovTheme').classList.add('show'); });
$('themeClose').addEventListener('click', ()=>$('ovTheme').classList.remove('show'));
$('ovTheme').addEventListener('click', e=>{ if(e.target===$('ovTheme')) $('ovTheme').classList.remove('show'); });
$('btnSettings').addEventListener('click', ()=>$('drawer').classList.add('show'));
$('drawerMask').addEventListener('click', ()=>$('drawer').classList.remove('show'));
$('drawerClose').addEventListener('click', ()=>$('drawer').classList.remove('show'));
$('tbPersona').addEventListener('click', ()=>{ renderPersonas(); $('ovPersona').classList.add('show'); });
$('personaClose').addEventListener('click', ()=>$('ovPersona').classList.remove('show'));
$('ovPersona').addEventListener('click', e=>{ if(e.target===$('ovPersona')) $('ovPersona').classList.remove('show'); });
$('cfgApiSave').addEventListener('click', saveApiConfig);
$('cfg_model_supports_thinking').addEventListener('change', syncThinkingControls);
$('cfgQqSave').addEventListener('click', saveQqConfig);
$('cfgQqStart').addEventListener('click', startQqBot);
$('cfgQqStop').addEventListener('click', stopQqBot);
$('cfgWxSave').addEventListener('click', saveWechatConfig);
$('cfgWxStart').addEventListener('click', startWechatServer);
$('cfgWxStop').addEventListener('click', stopWechatServer);
$('cfgSecSave').addEventListener('click', saveSecurityConfig);
// 通用 tab：开关实时保存
async function saveGeneralConfig(partial){
  const r=await api2('/api/web/config',{method:'POST',body:JSON.stringify({config:partial})});
  if(r.success){
    state.config={...state.config,...partial};
    if(('inspector_enabled' in partial) || ('inspector_interval' in partial) || ('inspector_startup_delay' in partial)){
      const delayEl=$('cfg_inspector_delay');
      const startupDelay=delayEl ? Math.max(0,parseInt(delayEl.value)||0)
        : Math.max(0,parseInt(state.config.inspector_startup_delay)||600);
      await api2('/api/web/inspector',{method:'POST',body:JSON.stringify({
        interval:parseInt(state.config.inspector_interval)||3600,
        startup_delay:startupDelay,
        running:!!state.config.inspector_enabled
      })});
    }
  }
}
const GEN_MAP={'cfg_debug_mode':'debug_mode','cfg_show_ai_thinking':'show_ai_thinking',
  'cfg_auto_backup':'auto_backup_short_term','cfg_browser_headful':'browser_headful',
  'cfg_inspector_enabled':'inspector_enabled','cfg_inspector_qq':'inspector_allow_qq'};
Object.keys(GEN_MAP).forEach(id=>{
  const el=$(id); if(el) el.addEventListener('change',()=>saveGeneralConfig({[GEN_MAP[id]]:el.checked}));
});
const genInt=$('cfg_inspector_interval');
if(genInt) genInt.addEventListener('change',()=>saveGeneralConfig({inspector_interval:parseInt(genInt.value)||3600}));
const genDelay=$('cfg_inspector_delay');
if(genDelay) genDelay.addEventListener('change',()=>saveGeneralConfig({inspector_startup_delay:Math.max(0,parseInt(genDelay.value)||0)}));
const genOwnerAddr=$('cfg_owner_address');
if(genOwnerAddr) genOwnerAddr.addEventListener('change',()=>saveGeneralConfig({owner_address:genOwnerAddr.value.trim()}));
const genFunCombined=$('cfg_fun_combined');
if(genFunCombined) genFunCombined.addEventListener('change',()=>saveGeneralConfig({fun_mode_combined:genFunCombined.checked}));

init();

// ═══════════ 眼镜/手机派来的任务 → 聊天流 ═══════════
const _seenLinkTasks = new Set();
let _linkPollBusy=false;
async function linkTaskPoll(){
  // A task the glasses or the phone started is handled exactly like a message typed in the box: put the text in the
  // input and call send(). That reuses the streaming chat path, so the wearer sees the thinking and tool steps.
  // A stream that never closes leaves state.generating true for ever, and every later request is then treated as
  // "busy" and dropped - which looked exactly like the computer ignoring the glasses. Release it on a watchdog.
  if(state.generating && window.__genAt && (Date.now()-window.__genAt) > 30000){
    state.generating=false; state.curMsg=null;
    try{ const b=$('sendBtn'); if(b){ b.textContent='➤'; b.classList.remove('stop'); } }catch(e){}
    console.log('[LINK] watchdog released a stuck stream');
  }
  if(_linkPollBusy) return;
  _linkPollBusy=true;
  try{
    const r=await api2('/api/web/link_tasks');
    if(!r || !r.success) return;
    const list=(r.data&&r.data.tasks)||[];
    const now=Date.now()/1000;
    for(const t of list.slice(0,10)){
      const id=t.task_id||''; if(!id||_seenLinkTasks.has(id)) continue;
      const raw=(t.task||'').trim();
      if(raw.indexOf('智能眼镜')<0 && raw.indexOf('手机')<0) continue;
      if(t.created_at && (now-t.created_at) > 300) { _seenLinkTasks.add(id); continue; }
      if(state.generating) return;                 // busy: retry on the next tick
      const m=raw.match(/^\[来自([^\]]+)\]\s*([\s\S]*)$/);
      const origin=m?m[1]:'';
      const text=(m?(m[2]||raw):raw)||raw;
      $('input').value=text;
      await send(origin?('来自'+origin):undefined);
      _seenLinkTasks.add(id);                      // only after it is really on its way
      console.log('[LINK] sent as user message', id, text);
    }
  }catch(e){ console.log('[LINK] poll error', e); }
  finally{ _linkPollBusy=false; }
}
setInterval(()=>{ try{ if(!document.hidden) linkTaskPoll(); }catch(e){} }, 1000);



