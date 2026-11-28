/*
 * prov_page.c —— 配网页(手机浏览器打开 http://192.168.4.1 看到的页面; 内嵌, 不落文件)
 *
 * 作用(DESIGN.md §5.1 第 3 步): 手机从设备扫描到的热点列表里选 WiFi → 填密码 → 提交。
 * 约定:
 *   - 页面只用浏览器原生能力(fetch/JSON), 不引任何第三方脚本 —— 不增加许可负担,
 *     也不依赖外网(手机此刻连在设备热点上, 没有外网);
 *   - 选列表里的热点时提交序号(ap), 设备按序号取原始的热点名字节(热点名可能不是
 *     合法 UTF-8, 网页上看到的是净化过的显示名, 不能拿显示名去连); 手输的提交名字(ssid);
 *   - 提交后设备会去连那个 WiFi, 热点会跟着换无线信道, 这条请求很可能中途断掉 —— 所以
 *     断了不算失败, 改为轮询 /api/status 等结果(最多 25 秒); 设备屏幕是权威结果;
 *   - 配色与设备屏幕一致(DESIGN.md §3.1)。
 * 接口: GET / | GET /api/scan | GET /api/status | POST /api/creds(见 prov_web.c)
 */
#include "prov_page.h"

const char prov_web_html[] = R"HTML(<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="robots" content="noindex">
<meta name="referrer" content="no-referrer">
<title>esp-pod 配网</title>
<style>
:root{--bg:#121212;--card:#1e1e1e;--line:#2a2a2a;--fg:#f2f2f2;--fg2:#a7a7a7;--fg3:#5a5a5a;--red:#ec4141}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
body{margin:0 auto;padding:24px 16px 40px;max-width:480px;background:var(--bg);color:var(--fg);
font:16px/1.5 -apple-system,BlinkMacSystemFont,"PingFang SC","Noto Sans CJK SC","Microsoft YaHei",sans-serif}
h1{font-size:22px;margin:8px 0}h1 small{color:var(--fg2);font-size:14px;font-weight:normal;margin-left:8px}
#st{color:var(--fg2);min-height:44px;padding:10px 0}#st.bad{color:var(--red)}
ul{list-style:none;margin:0;padding:0;border-radius:12px;background:var(--card);overflow:hidden}
li{display:flex;align-items:center;gap:12px;padding:13px 16px;border-bottom:1px solid var(--line);cursor:pointer}
li:last-child{border-bottom:0}li.on{background:#2c1a1a;box-shadow:inset 3px 0 0 var(--red)}li.dis{color:var(--fg3)}
.nm{flex:1;min-width:0;word-break:break-all}.nm small{display:block;color:var(--fg2);font-size:12px}
.bar{width:20px;height:14px;position:relative;flex:none}
.bar i{position:absolute;bottom:0;width:4px;border-radius:1px;background:var(--line)}.bar i.on{background:var(--fg2)}
li.on .bar i.on{background:var(--red)}
label{display:block;margin:20px 0 6px;color:var(--fg2);font-size:14px}
input{width:100%;font-size:16px;padding:12px;border-radius:12px;border:1px solid var(--line);background:var(--card);color:var(--fg);outline:none}
input:focus{border-color:var(--red)}input:disabled{opacity:.4}
details{margin-top:12px;color:var(--fg2);font-size:14px}summary{cursor:pointer;padding:8px 0}
button{width:100%;font-size:17px;padding:14px;border:0;border-radius:28px;cursor:pointer;margin-top:16px}
#go{background:var(--red);color:#fff}#rescan{background:var(--card);color:var(--fg);margin-top:10px}
button:disabled{opacity:.45;cursor:default}
</style>
</head>
<body>
<h1>esp-pod <small id="ap"></small></h1>
<div id="st">正在搜索附近的 WiFi…</div>
<ul id="aps"></ul>
<button id="rescan">重新搜索</button>
<details><summary>列表里没有? 手动输入 WiFi 名称</summary>
<input id="manual" type="text" maxlength="32" placeholder="WiFi 名称(区分大小写)" autocomplete="off" autocapitalize="off" spellcheck="false">
</details>
<label id="plab">WiFi 密码</label>
<input id="pass" type="password" maxlength="64" placeholder="选一个 WiFi 后输入密码" autocomplete="off" autocapitalize="off" spellcheck="false">
<button id="go" disabled>连接</button>
<script>
var aps=[],sel=-1,busy=false;
function $(i){return document.getElementById(i)}
function st(t,bad){var e=$('st');e.textContent=t||'';e.className=bad?'bad':''}
function sleep(ms){return new Promise(function(r){setTimeout(r,ms)})}
function secName(s){return s==='open'?'开放网络':(s==='psk'?'需要密码':'设备不支持')}
function bars(n){var h='';for(var i=0;i<4;i++)h+='<i class="'+(i<n?'on':'')+'" style="left:'+(i*5)+'px;height:'+(4+i*3)+'px"></i>';
return '<span class="bar">'+h+'</span>'}
function render(){
  var ul=$('aps');ul.innerHTML='';
  for(var i=0;i<aps.length;i++)(function(a,i){
    var li=document.createElement('li');
    if(a.sec==='unsupported')li.className='dis';
    if(i===sel)li.className+=' on';
    li.innerHTML=bars(a.bars)+'<div class="nm"></div>';
    var nm=li.querySelector('.nm');
    nm.appendChild(document.createTextNode(a.ssid));
    var s=document.createElement('small');
    s.textContent=a.rssi+' dBm · '+secName(a.sec)+(i===sel?' · 已选中':'');
    nm.appendChild(s);
    li.onclick=function(){
      if(busy)return;
      if(a.sec==='unsupported'){st('这个 WiFi 的加密方式设备不支持, 换一个吧。',true);return}
      sel=i;$('manual').value='';render();update();
      st(a.sec==='open'?'已选中, 点"连接"即可':'请输入 WiFi 密码, 再点"连接"');
      if(a.sec==='psk')$('pass').focus();
    };
    ul.appendChild(li);
  })(aps[i],i);
}
function update(){
  var a=aps[sel],m=$('manual').value.trim(),open=(sel>=0&&a.sec==='open');
  $('pass').disabled=open;$('plab').style.display=open?'none':'';
  $('go').disabled=busy||!(sel>=0||m.length>0);
}
async function scan(){
  if(busy)return;
  sel=-1;$('pass').value='';$('manual').value='';
  st('正在搜索附近的 WiFi…(约 3 秒)');render();update();
  try{var r=await fetch('/api/scan',{cache:'no-store'});var j=await r.json();aps=Array.isArray(j)?j:[]}
  catch(e){aps=[];render();st('搜索失败: 与设备的热点断开了? 请重新连接热点后刷新页面。',true);return}
  if(!aps.length){st('没有搜索到 WiFi。把手机拿到路由器旁边, 点"重新搜索"。',true)}
  else st('点一个 WiFi, 然后输入密码。');
  render();update();
}
function ok(){st('已连上 WiFi! 设备的热点马上关闭, 可以把手机的 WiFi 切回家里了。');$('aps').innerHTML='';aps=[];sel=-1}
async function go(){
  if(busy)return;
  var body={password:$('pass').value};
  if(sel>=0)body.ap=sel;else body.ssid=$('manual').value.trim();
  busy=true;update();$('rescan').disabled=true;
  st('正在连接…(最多 20 秒, 请不要锁屏)');
  try{
    var r=await fetch('/api/creds',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify(body)});
    var j=await r.json();
    if(j.ok){ok();busy=false;$('rescan').disabled=false;return}
    st('连接失败: '+(j.error||'未知原因'),true);
  }catch(e){
    st('正在确认连接结果…');
    var done=false;
    for(var i=0;i<25;i++){
      await sleep(1000);
      try{
        var r2=await fetch('/api/status',{cache:'no-store'});var s=await r2.json();
        if(s.state==='success'){ok();done=true;break}
        if(s.state==='failed'){st('连接失败: '+(s.msg||'未知原因'),true);done=true;break}
        if(s.state==='wait'||s.state==='phone'){st('设备没有在连接, 请重新选 WiFi 再试。',true);done=true;break}
      }catch(_){}
    }
    if(!done)st('没有收到设备的答复。请看设备屏幕: 显示"已连上 WiFi"就完成了; 否则重新连接本热点后再试。',true);
  }
  busy=false;$('rescan').disabled=false;update();
}
$('rescan').onclick=scan;$('go').onclick=go;
$('manual').oninput=update;$('pass').oninput=update;
scan();
</script>
</body>
</html>
)HTML";
