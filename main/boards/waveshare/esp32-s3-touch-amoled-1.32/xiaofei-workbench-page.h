#pragma once
static constexpr char kWorkbenchPage[] = R"HTML(
<!doctype html><html lang="zh"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>小菲 · 控制台</title>
<style>body{background:#11131b;color:#f1eefb;font:17px system-ui;margin:0}main{max-width:520px;margin:auto;padding:32px 20px}section{background:#202230;padding:20px;border-radius:16px;margin:16px 0}button,input{font:inherit}button{background:#cec4ff;color:#1d1930;border:0;padding:10px;margin:5px;border-radius:8px}input{width:100%}input[type=password]{box-sizing:border-box;padding:9px;border-radius:8px}</style>
<main><h1>小菲</h1><section><label for="key">设备控制码</label><input id="key" type="password" autocomplete="off"><button id="connect">连接</button><p id="message" role="status">等待连接</p></section>
<section><strong id="wifi">Wi-Fi —</strong><p id="battery">电量 —</p><label for="volume" id="voltext">音量</label><input id="volume" type="range" min="0" max="100" disabled></section>
<section><button data-command="focus-start">继续 / 开始倒计时</button><button data-command="focus-pause">暂停倒计时</button><button data-command="focus-cancel">取消倒计时</button><button data-command="talk">开始对话</button><button data-command="end">结束对话</button></section></main>
<script>
const el=id=>document.getElementById(id);
let key='';
async function api(command){
 const response=await fetch('/api/control',{method:'POST',headers:{'X-Xiaofei-Key':key},body:command});
 if(!response.ok)throw Error(response.status===403?'控制码不正确':'设备暂时无法处理');
 return response.json();
}
async function run(command){
 try{
  const data=await api(command);el('message').textContent=command==='status'?'已连接':'指令已发送';
  el('wifi').textContent='Wi-Fi '+data.rssi+' dBm';el('battery').textContent='电量 '+(data.battery<0?'—':'约 '+data.battery+'%');
  if(command==='status'){el('volume').value=data.volume;el('voltext').textContent='音量 '+data.volume+'%';el('volume').disabled=false;}
 }catch(e){el('message').textContent=e.message}
}
el('connect').onclick=()=>{key=el('key').value;run('status')};
el('volume').oninput=()=>el('voltext').textContent='音量 '+el('volume').value+'%';
el('volume').onchange=()=>run('volume='+el('volume').value);
document.querySelectorAll('[data-command]').forEach(button=>button.onclick=()=>run(button.dataset.command));
</script></html>
)HTML";

