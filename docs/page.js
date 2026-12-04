// The language of the small pages (join.html, account.html): chosen as the main page chooses
// it (index.html), and lang/<code>.json laid over the English they are written in.
var LANGUAGES=["en","pt","es","fr","de","it","ja","zh"],LANGUAGE="en",TEXTS={};
try{var q=new URLSearchParams(location.search).get("lang"),s=localStorage.getItem("lang"),
  known=function(l){return LANGUAGES.indexOf(l)>=0};
  LANGUAGE=known(q)?q:known(s)?s:(navigator.languages||[navigator.language||"en"]).map(function(l){return l.toLowerCase().slice(0,2)}).filter(known)[0]||"en"}catch(e){}
// A text made by the page's script: the translation, or the English given.
function text(key,english){return TEXTS[key]||english}
// Settles when the page reads in its language.
var texts=LANGUAGE==="en"?Promise.resolve():fetch("lang/"+LANGUAGE+".json").then(function(r){return r.json()}).then(function(t){
  TEXTS=t;
  var root=document.documentElement;
  root.lang={pt:"pt-BR",zh:"zh-Hans"}[LANGUAGE]||LANGUAGE;root.setAttribute("translate","no");
  document.querySelectorAll("[data-i]").forEach(function(e){var v=t[e.dataset.i];if(v)e.innerHTML=v});
  if(document.body.dataset.title&&t[document.body.dataset.title])document.title="SC64 Link: "+t[document.body.dataset.title];
}).catch(function(){});
