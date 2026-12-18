'use strict';
// No credentials, server, cloud calls or npm install required.
const fs = require('node:fs');
const path = require('node:path');
const crypto = require('node:crypto');
const vm = require('node:vm');
const assert = require('node:assert/strict');

const home = __dirname;
const command = process.argv[2] || 'preview';
const target = path.resolve(process.argv[3] || home);
const active = path.join(target, 'live', 'current.js');
const previous = path.join(target, 'live', 'previous.js');
const host = path.resolve(target, '..', 'astra.html');
const read = file => fs.readFileSync(file, 'utf8');
const source = name => read(path.join(home, name));
const json = value => JSON.stringify(value, null, 2) + '\n';
const digest = text => crypto.createHash('sha256').update(text).digest('hex');
const safeString = value => JSON.stringify(value).replaceAll('<', '\\u003c');
function write(file, value) {
  fs.mkdirSync(path.dirname(file), {recursive:true});
  const tmp = file + '.' + crypto.randomUUID() + '.tmp';
  fs.writeFileSync(tmp, value, {flag:'wx'});
  try { fs.renameSync(tmp, file); } finally { if (fs.existsSync(tmp)) fs.unlinkSync(tmp); }
}

const layouts = [
  ['wide', 'Astra • Co-working (wide)', 1920, 1080, '82c65d2a-5736-4970-9ed6-51b6ef181ec0'],
  ['portrait', 'Astra • Co-working (portrait)', 1080, 1920, 'b73994fe-44e3-48d3-8e75-68212b3bf144']
];

function compile() {
  const data = JSON.parse(source('Data.json'));
  const configs = JSON.parse(source('Configs.json'));
  const html = source('HTML.html'), css = source('CSS.css'), js = source('JS.js');
  assert(html.includes('id="astra-frame"') && html.includes('<canvas'), 'Missing frame');
  assert(!/<\/style/i.test(css) && !/<\/script/i.test(js), 'Unexpected end tag');
  assert(!/<script\b/i.test(html), 'Use JS.js for scripts');
  assert(css.includes('#astra-frame') && css.split('{').length === css.split('}').length, 'Check CSS');
  assert.deepEqual(Object.keys(data).sort(), Object.keys(configs).sort(), 'Settings must match Configs.json');
  for (const [key, field] of Object.entries(configs)) {
    const value = data[key];
    assert.equal(typeof value, typeof field.value, 'Invalid ' + key);
    if (field.type === 'color') assert(/^#[\da-f]{6}$/i.test(value), 'Invalid ' + key);
    if (field.type === 'slider') assert(Number.isInteger(value) && value >= field.options.min && value <= field.options.max, 'Invalid ' + key);
    field.value = value;
  }
  const localJs = '(() => { const Overlay = {data:' + safeString(data) + '};\n' + js + '\n})();';
  new vm.Script(localJs, {filename:'JS.js'});
  const document = '<!doctype html><html><head><meta charset="utf-8">' +
    '<style>html,body{margin:0;overflow:hidden;width:100%;height:100%}\n' + css +
    '</style></head><body>' + html + '<script>' + localJs +
    '\n(function ready(){if (document.querySelector("#astra-frame[data-ready]")) parent.postMessage("astra-ready","*"); else setTimeout(ready,50)})();</script></body></html>';
  const frame = {id:digest(document), html:document};
  const output = new Map();
  for (const [format, name, width, height, id] of layouts) {
    const layer = 'astraCW' + id.replaceAll('-','').slice(0,14);
    const module = {
      id:layer, css:{}, events:{register:[],triggers:[]}, lights:[], loaded:true,
      content:{js,css,data,html,codeId:'astra-coworking-' + format,configs,version:1},
      version:1, settings:{type:'custom', title:'Astra • Co-working'}, customCss:'', variables:{},
      autoHidelayer:{active:false,hideLayerAfter:10000},
      animateLayerVisibility:{active:false,exitAnimation:'fadeOut',enterAnimation:'fadeIn',exitAnimationDuration:1000,enterAnimationDuration:2000}
    };
    const settings = {metadata:{width,height},modules:{[layer]:module},layers:[{
      id:layer, css:{},group:null,state:{active:false,locked:false,visible:true},
      bounds:{x:0,y:0,scale:[null,null],width,height,matrix:'',rotate:0,zIndex:1,opacity:1}
    }]};
    output.set('Lumia-' + format + '.json', json({name,description:'Local co-working background for the matching Pulse Weaver Look.',settings}));
    output.set('PulseWeaver-' + format + '.json', json({
      name,id,width,height,elements:[],customHtml:html,customCss:css,customJs:localJs,
      eventDriven:false,durationMs:6000,externalUrl:'',triggerEvent:'',fontFamily:'Segoe UI',
      alertBox:false,alertVariations:[],textToSpeech:false,enterAnimation:'fade',exitAnimation:'fade'
    }));
  }
  output.set('frame.html',document);
  output.set('Preview.html',source('preview-template.html'));
  return {frame,output};
}

function updateLive(payload) {
  if (fs.existsSync(active)) {
    const before = read(active);
    if (before === payload) return;
    write(previous, before);
  }
  write(active,payload);
}
assert(['preview','take','install','undo'].includes(command), 'Choose preview, take, install or undo');
if (command === 'undo') {
  assert(fs.existsSync(previous) && fs.existsSync(active), 'No previous take');
  updateLive(read(previous));
  console.log('Restored the previous local take.');
} else {
  const {frame,output} = compile();
  for (const [file,value] of output) write(path.join(home, 'exports', file), value);
  if (command !== 'preview') {
    assert.equal(path.basename(target),'astra-coworking','Choose the astra-coworking directory inside show-graphics');
    if (command === 'take') assert(fs.existsSync(active) && read(host).includes('astra-live-host'), 'Install the frame first');
    const payload = 'window.astraFrame(' + safeString(frame) + ');\n';
    if (command === 'install') {
      if (fs.existsSync(host) && !read(host).includes('astra-live-host')) {
        const restore = path.join(target,'live','pre-install.html');
        if (!fs.existsSync(restore)) write(restore,read(host));
        assert.equal(read(restore),read(host),'Host has changed since backup');
      }
      const loader = source('host.js').replace('BOOTSTRAP', () => safeString(frame));
      new vm.Script(loader);
      write(host,'<!doctype html><meta charset="utf-8"><title>Astra • Co-working</title>' +
        '<style>html,body{margin:0;overflow:hidden;background:#0c0c20}iframe{border:none;position:absolute;inset:0;width:100%;height:100%}</style>' +
        '<body id="astra-live-host"><script>' + loader + '</script></body>');
    }
    updateLive(payload);
  }
  console.log(command, frame.id.slice(0,12), path.join(home,'exports','Preview.html'));
}
