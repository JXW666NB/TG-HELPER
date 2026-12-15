
'use strict';
const $=id=>document.getElementById(id);
const PAGE_TITLES={dashboard:'仪表盘',devices:'设备',sensors:'传感器',triggers:'触发器',mqtt:'MQTT',servers:'服务器',logs:'日志',inspector:'主动智能'};
const ALL_THEMES=['darkly','cyborg','vapor','solar','superhero','flatly','litera','cosmo','minty','lumen','sandstone','yeti','pulse','united','journal','simplex','cerulean'];
let DARK_THEMES=['darkly','cyborg','vapor','solar','superhero','dark'];
let _mqttTimer=null, _devEditName=null, _trigEditName=null, _trigEditEnabled=true;

function escapeHtml(s){ return (s||'').replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;'); }
function escAttr(s){ return (s||'').replace(/&/g,'&amp;').replace(/</g,'&lt;').replace(/>/g,'&gt;').replace(/"/g,'&quot;'); }
async function api(url,opts={}){ try{ const r=await fetch(url,{headers:{'Content-Type':'application/json'},...opts}); return await r.json(); }catch(e){ return {success:false,error:'网络错误: '+e.message}; } }
function miMsg(el,text,isErr){ const m=$(el); if(!m) return; m.textContent=text||''; m.className='msg-bar'+(isErr?' err':''); }
function devIcon(d){ if(d.icon) return d.icon; return {bool:'💡',complex:'⚙️'}[d.device_type]||'📦'; }
function applyTheme(t){
  document.body.classList.remove('light');
  ALL_THEMES.forEach(x=>document.body.classList.remove('theme-'+x));
  document.body.classList.add('theme-'+t);
  if(!DARK_THEMES.includes(t)) document.body.classList.add('light');
}

// ═══════════ 导航 ═══════════
document.querySelectorAll('.nav-btn[data-page]').forEach(b=>{
  b.addEventListener('click',()=>{
    document.querySelectorAll('.nav-btn[data-page]').forEach(x=>x.classList.remove('active'));
    b.classList.add('active');
    document.querySelectorAll('.page').forEach(p=>p.classList.remove('active'));
    $('page-'+b.dataset.page).classList.add('active');
    $('pageTitle').textContent=PAGE_TITLES[b.dataset.page];
    loadPage(b.dataset.page);
  });
});
$('backMain').addEventListener('click',()=>{ location.href='/web/index.html'; });
$('refreshBtn').addEventListener('click',()=>{ loadPage(document.querySelector('.nav-btn.active').dataset.page); loadServers(); });
function loadPage(p){
  if(_mqttTimer){ clearInterval(_mqttTimer); _mqttTimer=null; }
  if(p==='dashboard')loadDashboard();
  else if(p==='devices')loadDevices();
  else if(p==='sensors')loadSensors();
  else if(p==='triggers')loadTriggers();
  else if(p==='mqtt')loadMqttTab();
  else if(p==='servers')loadServersPage();
  else if(p==='logs')loadIotLogs();
  else if(p==='inspector')loadInspector();
}

// ═══════════ 仪表盘 ═══════════
async function loadDashboard(){
  const [dev,sen,trg,logs]=await Promise.all([
    api('/api/web/devices'),api('/api/web/sensors'),api('/api/web/triggers'),api('/api/web/iot/logs?limit=8')]);
  const devs=(dev.success&&dev.data.devices)||[], sens=(sen.success&&sen.data.sensors)||[],
        trgs=(trg.success&&trg.data.triggers)||[];
  $('stDevices').textContent=devs.length; $('stSensors').textContent=sens.length; $('stTriggers').textContent=trgs.length;
  const logsArr=(logs.success&&logs.data.logs)||[];
  $('stLogs').textContent=logsArr.length;
  $('dashDevices').innerHTML=devs.length? devs.map(d=>`
    <div class="mi-card">
      <div class="mi-ic">${devIcon(d)}</div>
      <div class="mi-name">${escapeHtml(d.name)}</div>
      <div class="mi-meta"><span class="tag">${escapeHtml(d.protocol)}</span></div>
      <div class="mi-ctrl">${devControls(d)}</div>
    </div>`).join('') : '<div class="empty" style="grid-column:1/-1">暂无设备</div>';
  $('dashLogs').innerHTML=logsArr.length? logsArr.map(l=>`<div style="font-size:12.5px;color:var(--sub);padding:5px 0;border-bottom:1px dashed var(--border)">
    <span style="color:var(--muted)">${escapeHtml(l.timestamp||'')}</span> ${escapeHtml(l.device_name||l.trigger_name||'')} ${escapeHtml(l.command||l.message||l.result||'')}</div>`).join('')
    :'<div class="empty">暂无日志</div>';
}

// ═══════════ 设备 ═══════════
async function loadDevices(){
  const grid=$('devicesGrid'); if(!grid) return;
  grid.innerHTML='<div class="empty" style="grid-column:1/-1">加载中…</div>';
  const r=await api('/api/web/devices');
  const list=(r.success&&r.data.devices)||[];
  const sel=$('freeDev');
  if(sel){
    const prev=sel.value;
    sel.innerHTML=list.map(d=>`<option value="${escAttr(d.name)}">${escapeHtml(d.name)}</option>`).join('');
    if(prev && list.some(d=>d.name===prev)) sel.value=prev;
  }
  if(!list.length){ grid.innerHTML='<div class="empty" style="grid-column:1/-1">暂无设备，点击「➕ 添加设备」开始</div>'; return; }
  grid.innerHTML=list.map(d=>`<div class="mi-card">
      <div class="mi-ic">${devIcon(d)}</div>
      <div class="mi-name">${escapeHtml(d.name)}</div>
      <div class="mi-meta"><span class="tag">${escapeHtml(d.protocol)}</span><span class="tag ${d.device_type==='bool'?'grn':'red'}">${d.device_type==='bool'?'开关':'预设'}</span></div>
      <div class="mi-ctrl">${devControls(d)}</div>
      <div class="mi-ops">
        <button class="mini-btn" onclick="devEditOpen('${escAttr(d.name)}')">✏️ 编辑</button>
        <button class="mini-btn" onclick="devDelete('${escAttr(d.name)}')">🗑️ 删除</button>
      </div>
    </div>`).join('');
}
function devControls(d){
  if(d.device_type==='bool'){
    return `<button class="mi-btn on" onclick="devControl('${escAttr(d.name)}','on')">开</button>
            <button class="mi-btn off" onclick="devControl('${escAttr(d.name)}','off')">关</button>`;
  }
  const ps=(d.presets||[]).map(p=>`<button class="mi-btn" onclick="devControl('${escAttr(d.name)}','${escAttr(p.name)}')">${escapeHtml(p.name)}</button>`).join('');
  return ps||'<span style="font-size:11px;color:var(--muted)">无预设</span>';
}
async function devControl(name, cmd){
  miMsg('devicesMsg','正在控制「'+name+'」…');
  const r=await api('/api/web/devices/'+encodeURIComponent(name)+'/control',{method:'POST',body:JSON.stringify({command:cmd})});
  miMsg('devicesMsg',(r.success&&r.data&&r.data.result)||r.error||'控制失败',!r.success);
  loadDashboard();
}
async function devFreeSend(){
  const name=$('freeDev').value;
  const cmd=$('freeCmd').value.trim();
  if(!name){ miMsg('freeMsg','请先添加设备',true); return; }
  if(!cmd){ miMsg('freeMsg','请输入指令',true); return; }
  miMsg('freeMsg','正在发送…');
  const r=await api('/api/web/devices/'+encodeURIComponent(name)+'/control',{method:'POST',body:JSON.stringify({command:cmd})});
  miMsg('freeMsg',(r.success&&r.data&&r.data.result)||r.error||'发送失败',!r.success);
  if(r.success) loadDashboard();
}
async function devDelete(name){
  if(!confirm('确定删除设备「'+name+'」？')) return;
  const r=await api('/api/web/devices/'+encodeURIComponent(name),{method:'DELETE'});
  if(r.success){ miMsg('devicesMsg','已删除'); loadDevices(); loadDashboard(); } else { miMsg('devicesMsg',r.error||'删除失败',true); }
}
function devModalOpen(){
  _devEditName=null;
  $('devModalTitleText').textContent='➕ 添加设备';
  $('devName').value=''; $('devType').value='bool'; $('devProtocol').value='udp';
  $('devParams').value=''; $('devOnMsg').value='ON'; $('devOffMsg').value='OFF';
  $('devPresets').value=''; $('devNotes').value=''; $('devModalMsg').textContent='';
  $('devBoolRow').classList.remove('hidden'); $('devComplexRow').classList.add('hidden');
  $('ovDevice').classList.add('show');
}
async function devEditOpen(name){
  const r=await api('/api/web/devices');
  if(!r.success){ alert(r.error||'读取失败'); return; }
  const d=(r.data.devices||[]).find(x=>x.name===name);
  if(!d){ alert('设备不存在'); return; }
  _devEditName=name;
  $('devModalTitleText').textContent='✏️ 编辑设备：'+name;
  $('devName').value=d.name; $('devType').value=d.device_type||'bool'; $('devProtocol').value=d.protocol||'udp';
  $('devParams').value=JSON.stringify(d.params||{},null,2);
  $('devOnMsg').value=d.on_msg||'ON'; $('devOffMsg').value=d.off_msg||'OFF';
  $('devPresets').value=JSON.stringify(d.presets||[],null,2);
  $('devNotes').value=d.notes||''; $('devModalMsg').textContent='';
  $('devBoolRow').classList.toggle('hidden',(d.device_type||'bool')!=='bool');
  $('devComplexRow').classList.toggle('hidden',(d.device_type||'bool')==='bool');
  $('ovDevice').classList.add('show');
}
async function devSave(){
  const name=$('devName').value.trim();
  const device_type=$('devType').value;
  const protocol=$('devProtocol').value;
  if(!name){ miMsg('devModalMsg','请填写设备名称',true); return; }
  let params={}, presets=[];
  try{ params=JSON.parse($('devParams').value||'{}'); }catch(e){ miMsg('devModalMsg','参数 JSON 格式错误：'+e.message,true); return; }
  if(typeof params!=='object'||params===null){ miMsg('devModalMsg','参数必须是 JSON 对象',true); return; }
  const payload={name,device_type,protocol,params,notes:$('devNotes').value.trim()};
  if(device_type==='bool'){ payload.on_msg=$('devOnMsg').value||'ON'; payload.off_msg=$('devOffMsg').value||'OFF'; }
  else{ try{ presets=JSON.parse($('devPresets').value||'[]'); }catch(e){ miMsg('devModalMsg','预设 JSON 格式错误：'+e.message,true); return; }
        if(!Array.isArray(presets)){ miMsg('devModalMsg','预设必须是数组',true); return; } payload.presets=presets; }
  if(_devEditName){
    const up={...payload}; if(up.name!==_devEditName){ up.new_name=up.name; }
    delete up.name;
    const r=await api('/api/web/devices/'+encodeURIComponent(_devEditName),{method:'PUT',body:JSON.stringify(up)});
    if(r.success){ miMsg('devModalMsg','✅ 已保存'); setTimeout(()=>{ $('ovDevice').classList.remove('show'); loadDevices(); loadDashboard(); },400); }
    else{ miMsg('devModalMsg',r.error||'保存失败',true); }
  }else{
    const r=await api('/api/web/devices',{method:'POST',body:JSON.stringify(payload)});
    if(r.success){ miMsg('devModalMsg','✅ 已添加'); setTimeout(()=>{ $('ovDevice').classList.remove('show'); loadDevices(); loadDashboard(); },400); }
    else{ miMsg('devModalMsg',r.error||'添加失败',true); }
  }
}
$('devType').addEventListener('change',()=>{
  const t=$('devType').value;
  $('devBoolRow').classList.toggle('hidden',t!=='bool');
  $('devComplexRow').classList.toggle('hidden',t==='bool');
});

// ═══════════ 传感器 ═══════════
async function loadSensors(){
  const grid=$('sensorsGrid'); if(!grid) return;
  grid.innerHTML='<div class="empty" style="grid-column:1/-1">加载中…</div>';
  const [sr, lr] = await Promise.all([api('/api/web/sensors'), api('/api/web/iot/logs?limit=200')]);
  const list=(sr.success&&sr.data.sensors)||[];
  const logs=(lr.success&&lr.data.logs)||[];
  const lastMsg={};
  for(const lg of logs){ if(lg.device_name && lastMsg[lg.device_name]===undefined){ lastMsg[lg.device_name]=lg; } }
  if(!list.length){ grid.innerHTML='<div class="empty" style="grid-column:1/-1">暂无传感器，点击「➕ 添加传感器」开始</div>'; return; }
  grid.innerHTML=list.map(s=>{
    const l=lastMsg[s.name];
    const params=Object.entries(s.params||{}).map(([k,v])=>k+'='+v).join(' ');
    return `<div class="mi-card">
      <div class="mi-ic sensor">📡</div>
      <div class="mi-name">${escapeHtml(s.name)}</div>
      <div class="mi-meta"><span class="tag">${escapeHtml(s.protocol)}</span><span class="tag grn">${l?'在线':'等待消息'}</span></div>
      <div style="font-size:11px;color:var(--muted);word-break:break-all">${escapeHtml(params||'无参数')}</div>
      ${l?`<div class="mi-msg" style="font-size:11px;margin-bottom:0"><span class="tp">${escapeHtml(l.topic||'')}</span>${escapeHtml(String(l.message||'').slice(0,60))}</div>`:''}
      <div class="mi-ops"><button class="mini-btn" onclick="sensorDelete('${escAttr(s.name)}')">🗑️ 删除</button></div>
    </div>`;
  }).join('');
}
async function sensorDelete(name){
  if(!confirm('确定删除传感器「'+name+'」？')) return;
  const r=await api('/api/web/sensors/'+encodeURIComponent(name),{method:'DELETE'});
  if(r.success){ miMsg('sensorsMsg','已删除'); loadSensors(); loadDashboard(); } else { miMsg('sensorsMsg',r.error||'删除失败',true); }
}
function sensorModalOpen(){
  $('senName').value=''; $('senProtocol').value='udp'; $('senParams').value=''; $('senModalMsg').textContent='';
  $('ovSensor').classList.add('show');
}
async function sensorSave(){
  const name=$('senName').value.trim();
  if(!name){ miMsg('senModalMsg','请填写传感器名称',true); return; }
  let params={};
  try{ params=JSON.parse($('senParams').value||'{}'); }catch(e){ miMsg('senModalMsg','参数 JSON 格式错误：'+e.message,true); return; }
  if(typeof params!=='object'||params===null){ miMsg('senModalMsg','参数必须是 JSON 对象',true); return; }
  const r=await api('/api/web/sensors',{method:'POST',body:JSON.stringify({name,protocol:$('senProtocol').value,params})});
  if(r.success){ miMsg('senModalMsg','✅ 已添加'); setTimeout(()=>{ $('ovSensor').classList.remove('show'); loadSensors(); loadDashboard(); },400); }
  else{ miMsg('senModalMsg',r.error||'添加失败',true); }
}

// ═══════════ 触发器 ═══════════
async function loadTriggers(){
  const box=$('triggersList'); if(!box) return;
  box.innerHTML='<div class="empty">加载中…</div>';
  const tr=await api('/api/web/triggers');
  const list=(tr.success&&tr.data.triggers)||[];
  if(!list.length){ box.innerHTML='<div class="empty">暂无触发器，点击「➕ 添加触发器」开始（需先有传感器）</div>'; return; }
  box.innerHTML=list.map(t=>`
    <div class="mi-row">
      <div class="mi-ic trigger" style="width:34px;height:34px;font-size:17px">⚡</div>
      <div style="flex:1;min-width:0">
        <div class="mi-name">${escapeHtml(t.name)} ${t.enabled?'':'<span class="tag red">已停用</span>'}</div>
        <div class="mi-sub">传感器：${escapeHtml(t.sensor_name||'')}${t.match_pattern?' · 匹配「'+escapeHtml(t.match_pattern)+'」':''} · 任务 ${(t.tasks||[]).length} 个</div>
      </div>
      <label class="switch" title="启停"><input type="checkbox" ${t.enabled?'checked':''} onchange="triggerToggle('${escAttr(t.name)}',this.checked)"><span class="sl"></span></label>
      <div class="mi-ops" style="flex-direction:column;gap:4px;margin-top:0">
        <button class="mini-btn" onclick="triggerEditOpen('${escAttr(t.name)}')">✏️ 编辑</button>
        <button class="mini-btn" onclick="triggerDelete('${escAttr(t.name)}')">🗑️</button>
      </div>
    </div>`).join('');
}
async function triggerToggle(name, enabled){
  const r=await api('/api/web/triggers/'+encodeURIComponent(name)+'/toggle',{method:'POST',body:JSON.stringify({enabled})});
  if(!r.success){ miMsg('triggersMsg',r.error||'切换失败',true); loadTriggers(); }
  loadDashboard();
}
async function triggerDelete(name){
  if(!confirm('确定删除触发器「'+name+'」？')) return;
  const r=await api('/api/web/triggers/'+encodeURIComponent(name),{method:'DELETE'});
  if(r.success){ miMsg('triggersMsg','已删除'); loadTriggers(); loadDashboard(); } else { miMsg('triggersMsg',r.error||'删除失败',true); }
}
async function triggerModalOpen(){
  _trigEditName=null; _trigEditEnabled=true;
  $('trigModalTitleText').textContent='➕ 添加触发器';
  $('trigName').value=''; $('trigMatch').value=''; $('trigModalMsg').textContent='';
  await fillTrigSensorSelect('');
  $('trigTasks').innerHTML=''; taskAdd();
  $('ovTrigger').classList.add('show');
}
async function fillTrigSensorSelect(selected){
  const r=await api('/api/web/sensors');
  const list=(r.success&&r.data.sensors)||[];
  $('trigSensor').innerHTML=list.map(s=>`<option value="${escAttr(s.name)}" ${s.name===selected?'selected':''}>${escapeHtml(s.name)}</option>`).join('')||'<option value="">（无传感器，请先添加）</option>';
}
async function triggerEditOpen(name){
  const tr=await api('/api/web/triggers');
  const t=(tr.success&&tr.data.triggers||[]).find(x=>x.name===name);
  if(!t){ alert('触发器不存在'); return; }
  _trigEditName=name;
  _trigEditEnabled=!!t.enabled;
  $('trigModalTitleText').textContent='✏️ 编辑触发器：'+name;
  $('trigName').value=t.name; $('trigMatch').value=t.match_pattern||''; $('trigModalMsg').textContent='';
  await fillTrigSensorSelect(t.sensor_name||'');
  const tasks=Array.isArray(t.tasks)?t.tasks:[];
  $('trigTasks').innerHTML='';
  if(tasks.length===0) taskAdd();
  else tasks.forEach(tk=>taskAdd(tk));
  $('ovTrigger').classList.add('show');
}
function taskRowHtml(t){
  t=t||{};
  const type=t.type||'ai_notify';
  let paramHtml='';
  if(type==='ai_notify'){
    paramHtml=`<input class="task-param" data-k="prompt" placeholder="发给AI的消息（可选）" value="${escAttr(t.prompt||'')}">
      <label style="font-size:11px;color:var(--muted);flex-shrink:0">回传 <input type="checkbox" data-k="send_reply" ${t.send_reply?'checked':''}></label>`;
  }else if(type==='control_device'){
    paramHtml=`<input class="task-param" data-k="device_name" placeholder="设备名" value="${escAttr(t.device_name||'')}">
      <input class="task-p2" data-k="command" placeholder="指令 on/off/预设" value="${escAttr(t.command||'')}">`;
  }else if(type==='qq_notify'){
    paramHtml=`<input class="task-param" data-k="target_type" placeholder="private/group" value="${escAttr(t.target_type||'private')}">
      <input class="task-p2" data-k="target_id" placeholder="QQ号/群号" value="${escAttr(t.target_id||'')}">
      <input class="task-param" data-k="content" placeholder="消息内容" value="${escAttr(t.content||'')}" style="flex:1.4">`;
  }
  return `<div class="task-row">
    <select data-k="type" onchange="taskTypeChanged(this)">
      <option value="ai_notify" ${type==='ai_notify'?'selected':''}>通知AI</option>
      <option value="control_device" ${type==='control_device'?'selected':''}>控制设备</option>
      <option value="qq_notify" ${type==='qq_notify'?'selected':''}>QQ通知</option>
    </select>
    ${paramHtml}
    <button class="mini-btn" onclick="taskMove(this,-1)">↑</button>
    <button class="mini-btn" onclick="taskMove(this,1)">↓</button>
    <button class="mini-btn" onclick="taskDel(this)">✕</button>
  </div>`;
}
function taskAdd(t){
  const box=$('trigTasks'); if(!box) return;
  box.insertAdjacentHTML('beforeend', taskRowHtml(t));
}
function taskTypeChanged(sel){
  const row=sel.closest('.task-row');
  const t={};
  row.querySelectorAll('[data-k]').forEach(el=>{ if(el.type==='checkbox'){ t[el.dataset.k]=el.checked; } else { t[el.dataset.k]=el.value; } });
  row.outerHTML=taskRowHtml(t);
}
function taskDel(btn){ const row=btn.closest('.task-row'); if(row) row.remove(); }
function taskMove(btn, dir){
  const row=btn.closest('.task-row'); const box=row.parentNode;
  if(dir<0 && row.previousElementSibling){ box.insertBefore(row, row.previousElementSibling); }
  else if(dir>0 && row.nextElementSibling){ box.insertBefore(row.nextElementSibling, row); }
}
function collectTasks(){
  const rows=document.querySelectorAll('#trigTasks .task-row');
  const tasks=[];
  rows.forEach(row=>{
    const t={};
    row.querySelectorAll('[data-k]').forEach(el=>{
      if(el.tagName==='SELECT'){ t[el.dataset.k]=el.value; }
      else if(el.type==='checkbox'){ t[el.dataset.k]=el.checked; }
      else{ t[el.dataset.k]=el.value.trim(); }
    });
    if(t.type==='ai_notify' && !t.prompt && !t.send_reply) return;
    if(t.type==='control_device' && !t.device_name) return;
    if(t.type==='qq_notify' && !t.content) return;
    tasks.push(t);
  });
  return tasks;
}
async function triggerSave(){
  const name=$('trigName').value.trim();
  if(!name){ miMsg('trigModalMsg','请填写触发器名称',true); return; }
  const sensor_name=$('trigSensor').value;
  if(!sensor_name){ miMsg('trigModalMsg','请先选择关联传感器（需先添加传感器）',true); return; }
  const tasks=collectTasks();
  if(!tasks.length){ miMsg('trigModalMsg','至少需要一个有效任务',true); return; }
  const payload={name,sensor_name,match_pattern:$('trigMatch').value.trim(),tasks,enabled:_trigEditName?_trigEditEnabled:true};
  if(_trigEditName){
    const up={...payload}; if(up.name!==_trigEditName){ up.new_name=up.name; }
    delete up.name;
    const r=await api('/api/web/triggers/'+encodeURIComponent(_trigEditName),{method:'PUT',body:JSON.stringify(up)});
    if(r.success){ miMsg('trigModalMsg','✅ 已保存'); setTimeout(()=>{ $('ovTrigger').classList.remove('show'); loadTriggers(); loadDashboard(); },400); }
    else{ miMsg('trigModalMsg',r.error||'保存失败',true); }
  }else{
    const r=await api('/api/web/triggers',{method:'POST',body:JSON.stringify(payload)});
    if(r.success){ miMsg('trigModalMsg','✅ 已添加'); setTimeout(()=>{ $('ovTrigger').classList.remove('show'); loadTriggers(); loadDashboard(); },400); }
    else{ miMsg('trigModalMsg',r.error||'添加失败',true); }
  }
}

// ═══════════ MQTT ═══════════
async function loadMqttTab(){
  mqttRefreshStatus();
  if(_mqttTimer) clearInterval(_mqttTimer);
  _mqttTimer=setInterval(mqttRefreshStatus, 3000);
}
async function mqttRefreshStatus(){
  const [s1, s2] = await Promise.all([api('/api/web/servers/status'), api('/api/web/mqtt/sub/status')]);
  const b=$('mqttBrokerState'), sub=$('mqttSubState');
  if(b){ b.textContent = (s1.success && s1.data.mqtt && s1.data.mqtt.running) ? '状态：🟢 运行中（端口 '+s1.data.mqtt.port+'）' : '状态：⭕ 未运行'; }
  if(sub){
    const st=s2.success?s2.data:null;
    sub.textContent = st ? (st.running?('订阅客户端：🟢 已连接 '+st.host+':'+st.port+(st.error?'（'+st.error+'）':'')) : ('订阅客户端：⭕ 未连接'+(st.error?'（'+st.error+'）':''))) : '订阅客户端：未连接';
  }
  if(s2.success){ renderMqttTopics(s2.data.topics||[]); renderMqttMsgs(s2.data.messages||[]); }
}
function renderMqttTopics(topics){
  const box=$('mqttTopics'); if(!box) return;
  if(!topics.length){ box.innerHTML='<div style="font-size:11px;color:var(--muted)">尚未订阅主题</div>'; return; }
  box.innerHTML=topics.map(t=>`<div class="mi-row" style="margin-bottom:6px;padding:7px 10px">
      <span class="tag grn" style="flex-shrink:0">qos${t.qos||0}</span>
      <span class="mi-name" style="font-size:12.5px">${escapeHtml(t.topic)}</span>
      <button class="mini-btn" onclick="mqttDelTopic('${escAttr(t.topic)}')">✕</button>
    </div>`).join('');
}
function renderMqttMsgs(msgs){
  const box=$('mqttMessages'); if(!box) return;
  if(!msgs.length){ box.innerHTML='<div style="font-size:11px;color:var(--muted)">暂无消息</div>'; return; }
  box.innerHTML=msgs.slice(-60).map(m=>`<div class="mi-msg"><span class="t">${escapeHtml(m.ts)}</span><span class="tp">${escapeHtml(m.topic)}</span>${escapeHtml(String(m.payload||'').slice(0,120))}</div>`).join('');
}
async function mqttBrokerStart(){
  const port=$('mqttBrokerPort').value||1883;
  const r=await api('/api/web/servers/mqtt/start',{method:'POST',body:JSON.stringify({port})});
  miMsg('mqttMsg',r.success?'✅ 代理已启动':'启动失败：'+(r.error||''),!r.success);
  mqttRefreshStatus(); loadServers();
}
async function mqttBrokerStop(){
  const r=await api('/api/web/servers/mqtt/stop',{method:'POST'});
  miMsg('mqttMsg',r.success?'已停止':'停止失败：'+(r.error||''),!r.success);
  mqttRefreshStatus(); loadServers();
}
async function mqttSubConnect(){
  const r=await api('/api/web/mqtt/sub/connect',{method:'POST',body:JSON.stringify({host:$('mqttSubHost').value||'127.0.0.1',port:$('mqttSubPort').value||1883})});
  if(r.success && r.data && r.data.error){ miMsg('mqttMsg','连接失败：'+r.data.error,true); }
  else if(r.success){ miMsg('mqttMsg','✅ 已连接'); }
  else{ miMsg('mqttMsg','连接失败：'+(r.error||''),true); }
  mqttRefreshStatus();
}
async function mqttSubDisconnect(){
  const r=await api('/api/web/mqtt/sub/disconnect',{method:'POST'});
  miMsg('mqttMsg',r.success?'已断开':'断开失败：'+(r.error||''),!r.success);
  mqttRefreshStatus();
}
async function mqttAddTopic(){
  const topic=$('mqttTopicInput').value.trim();
  if(!topic){ miMsg('mqttMsg','请输入主题',true); return; }
  const r=await api('/api/web/mqtt/sub/topics',{method:'POST',body:JSON.stringify({topic})});
  if(r.success){ $('mqttTopicInput').value=''; miMsg('mqttMsg','✅ 已订阅 '+topic); }
  else{ miMsg('mqttMsg',r.error||'订阅失败',true); }
  mqttRefreshStatus();
}
async function mqttDelTopic(topic){
  const r=await api('/api/web/mqtt/sub/topics/'+encodeURIComponent(topic),{method:'DELETE'});
  if(!r.success){ miMsg('mqttMsg',r.error||'删除失败',true); }
  mqttRefreshStatus();
}
async function mqttClearMsgs(){
  await api('/api/web/mqtt/sub/messages/clear',{method:'POST'});
  mqttRefreshStatus();
}

// ═══════════ 日志 ═══════════
async function loadIotLogs(){
  const box=$('iotLogsList'); if(!box) return;
  box.innerHTML='<div class="empty">加载中…</div>';
  const r=await api('/api/web/iot/logs?limit=200');
  const logs=(r.success&&r.data.logs)||[];
  if(!logs.length){ box.innerHTML='<div class="empty">暂无日志</div>'; return; }
  box.innerHTML=logs.slice().reverse().map(l=>{
    const typeTag = {command:'<span class="tag grn">指令</span>', sensor:'<span class="tag">传感器</span>', trigger:'<span class="tag red">触发</span>'}[l.type]||'<span class="tag">'+escapeHtml(l.type||'')+'</span>';
    const body = l.command ? ('指令「'+escapeHtml(l.command)+'」→ '+escapeHtml(l.result||'')) :
                (l.trigger_name ? ('「'+escapeHtml(l.trigger_name)+'」 ← '+escapeHtml(l.message||'')) :
                (l.message ? escapeHtml(String(l.message).slice(0,140)) : ''));
    return `<div class="mi-msg"><span class="t">${escapeHtml(l.timestamp||'')}</span>${typeTag}<span class="tp">${escapeHtml(l.device_name||l.trigger_name||'')}</span>${body}</div>`;
  }).join('');
}
async function iotLogsClear(){
  if(!confirm('确定清空全部 IoT 日志？')) return;
  const r=await api('/api/web/iot/logs/clear',{method:'POST'});
  miMsg('iotLogsMsg',r.success?'已清空':'清空失败',!r.success);
  loadIotLogs();
}

// ═══════════ 主动智能 ═══════════
async function loadInspector(){
  const r=await api('/api/web/inspector');
  if(r.success){
    const d=r.data;
    $('inspectorState').textContent = d.running ? '状态：🟢 运行中（间隔 '+(d.interval||0)+' 秒）' : '状态：⭕ 未运行';
    $('inspectorInterval').value = d.interval||3600;
  }else{ $('inspectorState').textContent='状态：读取失败'; }
}
async function inspectorSave(){
  const interval=Math.max(10, parseInt($('inspectorInterval').value||'3600',10)||3600);
  const running=($('inspectorState').textContent||'').includes('运行中');
  const r=await api('/api/web/inspector',{method:'POST',body:JSON.stringify({interval, running})});
  if(r.success){ miMsg('inspectorMsg','✅ 已保存（间隔 '+interval+' 秒'+(running?'，运行中':'，已停止')+'）'); }
  else{ miMsg('inspectorMsg',r.error||'保存失败',true); }
  loadInspector();
}
async function inspectorSetRunning(running){
  const interval=Math.max(10, parseInt($('inspectorInterval').value||'3600',10)||3600);
  const r=await api('/api/web/inspector',{method:'POST',body:JSON.stringify({interval, running})});
  if(r.success){ miMsg('inspectorMsg', running?'✅ 巡检已启动':'⏹ 巡检已停止',false,true); }
  else{ miMsg('inspectorMsg',r.error||'操作失败',true); }
  loadInspector();
}
function inspectorStart(){ inspectorSetRunning(true); }
function inspectorStop(){ inspectorSetRunning(false); }
async function inspectorRun(){
  miMsg('inspectorMsg','🔍 正在执行巡检（AI 分析中，可能需数十秒）…');
  const r=await api('/api/web/inspector/run',{method:'POST'});
  if(r.success){ miMsg('inspectorMsg','✅ 巡检已触发，结果会写入 IoT 日志',false,true); }
  else{ miMsg('inspectorMsg',r.error||'巡检触发失败',true); }
}

// ═══════════ 服务器板块（MQTT 代理 + TCP 服务器） ═══════════
async function loadServersPage(){
  mqttRefreshStatus();
  loadServers();
  const s1=await api('/api/web/servers/status');
  if(s1.success){
    const t=s1.data.tcp||{};
    const el=$('tcpServerState');
    if(el){ el.textContent = t.running ? '状态：🟢 运行中（端口 '+(t.port||8888)+'）' : '状态：⭕ 未运行'; }
  }
}
async function tcpServerStart(){
  const port=$('tcpServerPort').value||8888;
  const r=await api('/api/web/servers/tcp/start',{method:'POST',body:JSON.stringify({port})});
  miMsg('serversMsg',r.success?'✅ TCP 服务器已启动（端口 '+port+'）':'启动失败：'+(r.error||''),!r.success);
  loadServersPage();
}
async function tcpServerStop(){
  const r=await api('/api/web/servers/tcp/stop',{method:'POST'});
  miMsg('serversMsg',r.success?'已停止':'停止失败：'+(r.error||''),!r.success);
  loadServersPage();
}

// ═══════════ 服务器状态徽章 ═══════════
async function loadServers(){
  const r=await api('/api/web/servers/status');
  if(r.success){
    const m=r.data.mqtt,t=r.data.tcp;
    $('mqttBadge').textContent='MQTT '+(m.running?'运行中':'已停止')+(m.port?' @'+m.port:'');
    $('tcpBadge').textContent='TCP '+(t.running?'运行中':'已停止')+(t.port?' @'+t.port:'');
    $('mqttBadge').classList.toggle('on',m.running);
    $('tcpBadge').classList.toggle('on',t.running);
  }
}

// ═══════════ 初始化 ═══════════
async function init(){
  try{
    const st=await api('/api/web/state');
    if(st.success) applyTheme(st.data.theme||'darkly');
  }catch(e){}
  try{
    const th=await api('/api/web/theme');
    if(th.success){ DARK_THEMES=th.data.dark_themes||DARK_THEMES; applyTheme(th.data.theme||'darkly'); }
  }catch(e){}
  loadDashboard();
  loadServers();
}
init();


// ═══════════ TGOS 设备（自动扫描 / 入网 / 绑定 / 网关 N1 / 控制） ═══════════
let _tgosGateways = [];

function tgosOpen(){
  $('ovTgos').classList.add('show');
  $('tgosListBox').innerHTML='';
  $('tgosMsg').textContent='';
  tgosRefreshGateways();
  tgosScan();
}
async function tgosRefreshGateways(){
  try{
    const r=await api('/api/web/iot/tgos/devices');
    const list=(r.success&&r.data&&r.data.devices)||[];
    _tgosGateways=list.filter(d=>d.kind==='gateway');
    const box=$('tgosGatewayBox');
    if(!box) return;
    if(!_tgosGateways.length){
      box.innerHTML='<div style="font-size:11.5px;color:var(--muted);border:1px dashed var(--line,#444);border-radius:8px;padding:6px 8px">未绑定 N1 网关：先绑定扫描到的网关，之后扫描到的其他设备可以「转交给 N1」统一管理。</div>';
      return;
    }
    box.innerHTML=_tgosGateways.map(g=>'<div style="border:1px solid var(--line,#333);border-radius:8px;padding:6px 8px;margin-bottom:6px;display:flex;justify-content:space-between;align-items:center;gap:8px">'
      + '<div><b>🌐 '+escapeHtml(g.name||g.ip)+'</b> <span style="font-size:11px;color:var(--muted)">'+escapeHtml(g.ip)+' · '+(g.online?'在线':'离线')+' · 子设备 '+(g.children_count||0)+'</span></div>'
      + '<div><button class="btn-mini" onclick="tgosGatewayRefresh(\''+escAttr(g.ip)+'\')">🔄 刷新子设备</button></div></div>').join('');
  }catch(e){}
}
function _tgosLampBtns(gwIp, name){
  const a=escAttr(gwIp), n=escAttr(name);
  const mk=(lab,cmd)=>'<button class="btn-mini" onclick="tgosRoute(\''+a+'\',\''+n+'\',\''+escAttr(cmd)+'\')">'+lab+'</button>';
  return mk('开','on')+mk('关','off')+mk('亮度80','brightness=80')+mk('亮度40','brightness=40')+mk('抬头','angle=60')+mk('低头','angle=180');
}
function _tgosRow(d, mode){
  const ip=d.ip||'';
  const name=d.name||ip;
  const kind=d.kind||'device';
  const bound=(d.bound===1||d.bound===true||d.known===true);
  const online=(d.online===true);
  const keyOk=(d.key_ok===true);
  const via=(d.via==='gateway');
  const gwIp=d.gateway_ip||'';
  const gws=_tgosGateways||[];
  const primaryGw=gws[0]||null;
  const inGateway = via || !!(primaryGw && Array.isArray(primaryGw.children) && primaryGw.children.some(c=>(c.ip===ip)||(c.name===name)));
  let badge='';
  if(mode==='scan'){
    if(kind==='gateway'){
      badge = bound ? '<span style="color:#3ba55d">已绑定网关</span>' : '<span style="color:#faa61a">未绑定网关</span>';
    } else if(inGateway){
      badge = '<span style="color:#3ba55d">已在 N1 旗下</span>';
    } else {
      badge = bound ? '<span style="color:#3ba55d">已绑定'+(d.key_ok?' · 密钥匹配':' · 密钥不匹配')+'</span>'
                    : '<span style="color:#faa61a">未绑定</span>';
    }
  } else {
    badge = online ? '<span style="color:#3ba55d">● 在线</span>' : '<span style="color:#ed4245">● 离线</span>';
    if(online && kind!=='gateway') badge += keyOk ? ' <span style="color:#3ba55d">· 密钥正确</span>' : ' <span style="color:#faa61a">· 密钥异常</span>';
  }
  let btns='';
  if(mode==='scan'){
    if(kind==='gateway'){
      if(!bound) btns += '<button class="btn-mini" onclick="tgosJoin(\''+ip+'\')">连接</button>'
                       + '<button class="btn-mini" onclick="tgosBind(\''+ip+'\')">确认绑定网关</button>';
    } else if(inGateway){
      btns = '<span style="font-size:11px;color:#3ba55d">由 N1 管理，无需电脑绑定</span>';
    } else if(primaryGw){
      if(primaryGw.ip!==ip) btns += '<button class="btn-mini" onclick="tgosAdopt(\''+escAttr(primaryGw.ip)+'\',\''+escAttr(ip)+'\')">⤵ 转交给 N1</button>';
      if(!bound) btns += '<button class="btn-mini" onclick="tgosBind(\''+escAttr(ip)+'\')">直接绑定电脑</button>';
    } else {
      if(!bound) btns += '<button class="btn-mini" onclick="tgosJoin(\''+ip+'\')">连接</button>'
                       + '<button class="btn-mini" onclick="tgosBind(\''+ip+'\')">确认绑定</button>';
    }
  } else {
    if(kind==='gateway'){
      btns += '<button class="btn-mini" onclick="tgosGatewayRefresh(\''+escAttr(ip)+'\')">🔄 刷新子设备</button>'
            + '<button class="btn-mini" onclick="tgosUnbind(\''+escAttr(ip)+'\')">解绑网关</button>';
    } else if(via){
      btns += _tgosLampBtns(gwIp, name)
            + '<button class="btn-mini" onclick="tgosGatewayRemove(\''+escAttr(gwIp)+'\',\''+escAttr(name)+'\')">移出网关</button>';
    } else if(d.profile && Array.isArray(d.profile.controls) && d.profile.controls.length){
      btns += d.profile.controls.map(c=>{
        const nm = escapeHtml(String(c.name || c.cmd || ''));
        const cmd = String(c.cmd || '').replace(/\\/g, '\\\\').replace(/'/g, "\\'");
        return '<button class="btn-mini" onclick="tgosCmd(\'' + ip + '\',\'' + cmd + '\')">' + nm + '</button>';
      }).join('') + '<button class="btn-mini" onclick="tgosUnbind(\''+ip+'\')">解绑</button>';
    } else {
      btns += '<button class="btn-mini" onclick="tgosCmd(\''+ip+'\',\'on\')">开</button>'
            + '<button class="btn-mini" onclick="tgosCmd(\''+ip+'\',\'off\')">关</button>'
            + '<button class="btn-mini" onclick="tgosCmd(\''+ip+'\',\'brightness=80\')">亮度80</button>'
            + '<button class="btn-mini" onclick="tgosCmd(\''+ip+'\',\'brightness=40\')">亮度40</button>'
            + '<button class="btn-mini" onclick="tgosCmd(\''+ip+'\',\'angle=60\')">抬头</button>'
            + '<button class="btn-mini" onclick="tgosCmd(\''+ip+'\',\'angle=180\')">低头</button>'
            + '<button class="btn-mini" onclick="tgosUnbind(\''+ip+'\')">解绑</button>';
    }
  }
  const sub = kind + ' · ' + ip + (d.fw?(' · '+d.fw):'') + (d.gateway_name?(' · 经网关 '+d.gateway_name):'');
  return '<div style="border:1px solid var(--line,#333);border-radius:8px;padding:8px;margin-bottom:8px">'
    + '<div style="display:flex;justify-content:space-between;align-items:center">'
    +   '<div><b>'+escapeHtml(name)+'</b> <span style="font-size:11px;color:var(--muted)">'+escapeHtml(sub)+'</span></div>'
    +   '<div style="font-size:11px">'+badge+'</div>'
    + '</div>'
    + '<div style="margin-top:6px;display:flex;flex-wrap:wrap;gap:6px">'+btns+'</div>'
    + '<div style="font-size:11px;color:var(--muted);margin-top:4px" id="tgosSt_'+ip.replace(/\./g,'_')+'"></div>'
    + '</div>';
}
async function tgosScan(){
  $('tgosMsg').textContent='扫描中…';
  $('tgosListBox').innerHTML='';
  await tgosRefreshGateways();
  const r=await api('/api/web/iot/tgos/scan');
  if(!r.success){ $('tgosMsg').textContent=r.error||'扫描失败'; return; }
  const list=(r.data&&r.data.devices)||[];
  if(!list.length){ $('tgosMsg').textContent='没有发现 TGOS 设备（确认设备已开机且与本机同一网段）'; return; }
  $('tgosMsg').textContent='发现 '+list.length+' 台设备';
  $('tgosListBox').innerHTML=list.map(d=>_tgosRow(d,'scan')).join('');
}
async function tgosList(){
  const r=await api('/api/web/iot/tgos/devices');
  if(!r.success){ $('tgosMsg').textContent=r.error||'读取失败'; return; }
  const list=(r.data&&r.data.devices)||[];
  _tgosGateways=list.filter(d=>d.kind==='gateway');
  if(!list.length){ $('tgosMsg').textContent='还没有绑定的 TGOS 设备'; $('tgosListBox').innerHTML=''; return; }
  const gwCount=_tgosGateways.length;
  $('tgosMsg').textContent='已绑定 '+list.length+' 项'+(gwCount?('（含 '+gwCount+' 个网关）'):'');
  $('tgosListBox').innerHTML=list.map(d=>_tgosRow(d,'bound')).join('');
}
async function tgosJoin(ip){
  $('tgosMsg').textContent='正在向 '+ip+' 发送入职通知…';
  const r=await api('/api/web/iot/tgos/join',{method:'POST',body:JSON.stringify({ip})});
  if(!r.success){ $('tgosMsg').textContent=r.error||'连接失败'; return; }
  const d=r.data||{};
  $('tgosMsg').textContent='✅ '+(d.name||ip)+' 已回应：'+d.ip+':'+(d.port||1225)+'，可以确认绑定';
  tgosScan();
}
async function tgosBind(ip){
  if(!confirm('确认绑定设备 '+ip+' 到这台电脑？\n绑定后设备每次开机自动与 TG Home 对暗号。')) return;
  $('tgosMsg').textContent='正在发送永久密钥…';
  const r=await api('/api/web/iot/tgos/bind',{method:'POST',body:JSON.stringify({ip})});
  if(!r.success){ $('tgosMsg').textContent=r.error||'绑定失败'; return; }
  $('tgosMsg').textContent='✅ 绑定成功，key_id='+((r.data&&r.data.key_id)||'');
  await tgosRefreshGateways();
  tgosList();
  if(typeof loadDevices==='function') loadDevices();
}
async function tgosCmd(ip,cmd){
  const r=await api('/api/web/iot/tgos/cmd',{method:'POST',body:JSON.stringify({ip,cmd})});
  const box=$('tgosSt_'+ip.replace(/\./g,'_'));
  const txt=r.success?('已发送 '+cmd+' → '+JSON.stringify(r.data||{})):(r.error||'失败');
  if(box) box.textContent=txt;
  $('tgosMsg').textContent=txt;
}
async function tgosRoute(gwIp,name,cmd){
  $('tgosMsg').textContent='经网关发送 '+cmd+' → '+name+'…';
  const r=await api('/api/web/iot/tgos/route',{method:'POST',body:JSON.stringify({gateway_ip:gwIp,name,cmd})});
  const txt=r.success?('已发送 '+cmd+' → '+JSON.stringify(r.data||{})):(r.error||'失败');
  $('tgosMsg').textContent=txt;
  if(typeof loadDashboard==='function') loadDashboard();
}
async function tgosAdopt(gwIp,ip){
  if(!confirm('把设备 '+ip+' 转交给网关 N1 管理？\n由 N1 负责入网/绑定/保管密钥，电脑之后只通过 N1 按名字控制它。')) return;
  $('tgosMsg').textContent='N1 正在接管 '+ip+'…';
  const r=await api('/api/web/iot/tgos/adopt',{method:'POST',body:JSON.stringify({gateway_ip:gwIp,ip})});
  if(!r.success){ $('tgosMsg').textContent=r.error||'转移失败'; return; }
  const d=r.data||{};
  $('tgosMsg').textContent='✅ '+(d.name||ip)+' 已转交给 N1';
  await tgosRefreshGateways();
  await tgosList();
  if(typeof loadDevices==='function') loadDevices();
  if(typeof loadDashboard==='function') loadDashboard();
}
async function tgosGatewayRefresh(gwIp){
  $('tgosMsg').textContent='正在刷新 N1 子设备…';
  const r=await api('/api/web/iot/tgos/gateway/refresh',{method:'POST',body:JSON.stringify({gateway_ip:gwIp})});
  if(!r.success){ $('tgosMsg').textContent=r.error||'刷新失败'; return; }
  const n=((r.data&&r.data.devices)||[]).length;
  $('tgosMsg').textContent='✅ 网关已刷新，下挂 '+n+' 台设备';
  await tgosRefreshGateways();
  await tgosList();
  if(typeof loadDevices==='function') loadDevices();
}
async function tgosGatewayRemove(gwIp,name){
  if(!confirm('从网关 N1 移除子设备「'+name+'」？（设备会恢复广播，可重新绑定）')) return;
  const r=await api('/api/web/iot/tgos/gateway/remove',{method:'POST',body:JSON.stringify({gateway_ip:gwIp,name})});
  if(!r.success){ $('tgosMsg').textContent=r.error||'移除失败'; return; }
  $('tgosMsg').textContent='已移出网关：'+name;
  await tgosRefreshGateways();
  await tgosList();
  if(typeof loadDevices==='function') loadDevices();
}
async function tgosUnbind(ip){
  if(!confirm('解绑设备 '+ip+'？（设备会恢复广播，可重新绑定）')) return;
  const r=await api('/api/web/iot/tgos/unbind',{method:'POST',body:JSON.stringify({ip})});
  $('tgosMsg').textContent=r.success?'已解绑':'解绑失败';
  await tgosRefreshGateways();
  tgosList();
  if(typeof loadDevices==='function') loadDevices();
}
