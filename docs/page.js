// The small pages (join.html, account.html, privacy.html): the theme and the language, kept
// as the main page keeps them (index.html), and lang/<code>.json laid over the English they
// are written in.
var LANGUAGES={en:"English",pt:"Português",es:"Español",fr:"Français",de:"Deutsch",it:"Italiano",ja:"日本語",zh:"简体中文"},LANGUAGE="en",TEXTS={};
(function(){
  var root=document.documentElement;
  try{var t=localStorage.getItem("theme");if(t==="light"||t==="dark")root.dataset.theme=t}catch(e){}
  try{var q=new URLSearchParams(location.search).get("lang"),s=localStorage.getItem("lang");
    LANGUAGE=LANGUAGES[q]?q:LANGUAGES[s]?s:(navigator.languages||[navigator.language||"en"]).map(function(l){return l.toLowerCase().slice(0,2)}).filter(function(l){return LANGUAGES[l]})[0]||"en"}catch(e){}
  if(LANGUAGE!=="en"){root.lang={pt:"pt-BR",zh:"zh-Hans"}[LANGUAGE]||LANGUAGE;root.setAttribute("translate","no");root.classList.add("wait")}
})();
// A text made by the page's script: the translation, or the English given.
function text(key,english){return TEXTS[key]||english}
// Settles when the page reads in its language and its header works.
var texts=new Promise(function(ready){document.addEventListener("DOMContentLoaded",function(){
  var root=document.documentElement,btn=document.getElementById("theme"),pick=document.getElementById("lang"),
      light=matchMedia("(prefers-color-scheme: light)");
  function now(){return root.dataset.theme||(light.matches?"light":"dark")}
  function label(){var to=now()==="light"?"dark":"light";btn.textContent=TEXTS["theme_"+to]||(to==="dark"?"Dark":"Light");btn.setAttribute("aria-label",TEXTS["theme_"+to+"_aria"]||"Switch to the "+to+" theme")}
  btn.onclick=function(){var t=now()==="light"?"dark":"light";root.dataset.theme=t;try{localStorage.setItem("theme",t)}catch(e){}label()};
  light.addEventListener("change",label);
  label();btn.hidden=false;
  pick.innerHTML=Object.keys(LANGUAGES).map(function(k){return '<option value="'+k+'">'+LANGUAGES[k]+"</option>"}).join("");
  pick.value=LANGUAGE;pick.hidden=false;
  pick.onchange=function(){try{localStorage.setItem("lang",pick.value)}catch(e){}if(location.search)location.search="";else location.reload()};
  function done(){root.classList.remove("wait");ready()}
  if(LANGUAGE==="en")return done();
  setTimeout(done,2500);
  fetch("lang/"+LANGUAGE+".json").then(function(r){return r.json()}).then(function(t){
    TEXTS=t;
    document.querySelectorAll("[data-i]").forEach(function(e){var v=t[e.dataset.i];if(v)e.innerHTML=v});
    var title=document.body.dataset.title;if(title&&t[title])document.title="SC64 Link: "+t[title];
    label();done();
  }).catch(done);
})});
