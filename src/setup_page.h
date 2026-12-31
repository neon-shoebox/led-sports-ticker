// Shown by the ticker's own WiFi network while it is being set up.
#pragma once
static const char SETUP_PAGE[] = R"HTML(<!doctype html><html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>Set up your ticker</title><style>
:root{color-scheme:light dark;--bg:#e9ecea;--card:#fbfcfb;--ink:#17201c;--soft:#586560;--line:#cfd6d2;--on:#17623f;--onink:#fff;--bad:#b3261e}
@media(prefers-color-scheme:dark){:root{--bg:#121715;--card:#1b2220;--ink:#e6ece9;--soft:#9aa8a2;--line:#35403c;--on:#5fd19a;--onink:#08140e;--bad:#ff8a80}}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--ink);font:16px/1.45 system-ui,-apple-system,sans-serif}main{max-width:440px;margin:auto;padding:28px 16px}
h1{font-size:22px;margin:0 0 6px}p{color:var(--soft);margin:0 0 18px}form{background:var(--card);border-radius:10px;padding:16px}label{display:block;margin-bottom:14px}label span{display:block;margin-bottom:4px}
select,input,button{font:inherit;color:inherit;width:100%;min-height:46px;border:1px solid var(--line);border-radius:8px;background:var(--bg);padding:8px 12px}button{background:var(--on);color:var(--onink);border:0;font-weight:600;cursor:pointer}button[disabled]{opacity:.6}
#m{min-height:24px;margin-top:14px;overflow-wrap:anywhere}.err{color:var(--bad)}[hidden]{display:none!important}:focus-visible{outline:3px solid var(--on);outline-offset:2px}</style></head><body><main>
<h1>Set up your ticker</h1><p>Choose your home WiFi. The ticker needs a 2.4 GHz network.</p>
<form id="f"><label><span>Network</span><select id="s"><option value="">Looking for networks…</option></select></label>
<label id="o" hidden><span>Network name</span><input id="n" maxlength="32" autocomplete="off" autocapitalize="off"></label>
<label><span>Password</span><input id="p" type="password" maxlength="63" autocomplete="off"></label><button id="b">Connect</button><div id="m" role="status"></div></form></main><script>
const $=i=>document.getElementById(i),say=(t,e)=>{$('m').textContent=t;$('m').className=e?'err':''};
$('s').onchange=()=>$('o').hidden=$('s').value!='\n';
async function scan(){let L=[];try{L=await(await fetch('/scan')).json()}catch(e){}$('s').replaceChildren(...L.map(x=>new Option(x,x)),new Option('Another network…','\n'));$('s').onchange()}scan();
$('f').onsubmit=async e=>{e.preventDefault();const s=$('s').value=='\n'?$('n').value:$('s').value;if(!s){say('Choose a network',1);return}$('b').disabled=true;say('Connecting…');
 try{const r=await fetch('/wifi',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({ssid:s,pass:$('p').value})});if(!r.ok)throw 0}catch(x){say('Could not reach the ticker. Try again.',1);$('b').disabled=false;return}
 for(let i=0;i<30;i++){await new Promise(r=>setTimeout(r,1000));try{const j=await(await fetch('/wifi')).json();if(j.state=='ok'){say('Connected. Rejoin your home WiFi, then open http://'+j.name+'.local or http://'+j.ip);return}if(j.state=='failed'){say('Could not connect. Check the password and try again.',1);$('b').disabled=false;return}}catch(x){}}
 say('The ticker stopped answering. If its display shows an address, it worked.');$('b').disabled=false}</script></body></html>)HTML";
