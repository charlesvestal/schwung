import test from 'node:test';
import assert from 'node:assert/strict';
import {readFileSync} from 'node:fs';
import vm from 'node:vm';

// capabilities.claims_surface: a module drawing its own screen (ui_chain.js ->
// COMPONENT_EDIT) takes the pads and/or steps from Move the way the Scenes
// screen does -- host_scene_surface bits set while its screen owns the pads
// and is on screen, cleared on every exit, so the shim strips Move's LEDs
// while it is up and replays Move's colours when it goes.
//
// The REAL reconcilePadBlock() and moduleClaimedSurface() run here, lifted out
// of shadow_ui.js; only the host bindings are stubbed.

const root=new URL('../../',import.meta.url);
const source=readFileSync(new URL('src/shadow/shadow_ui.js',root),'utf8');
function fn(name){
  const start=source.indexOf('function '+name+'(');assert.ok(start>=0,name);
  const end=source.indexOf('\n}',start);assert.ok(end>start,name);
  return source.slice(start,end+2);
}
function line(text){assert.ok(source.includes(text),text);return text;}

const VIEWS={CHAIN_EDIT:1,COMPONENT_EDIT:4,SCENES:9};

function harness(){
  const surface=[];const padBlock=[];const claimedCalls=[];
  const metas={};let metaReads=0;
  const c={VIEWS,console:{log(){}},
    view:VIEWS.CHAIN_EDIT,coRun:false,displayMode:1,textEntry:false,
    loadedModuleUi:null,loadedModuleId:'',
    scenesScreen:{paintLeds(){c.scenePaints++;}},scenePaints:0,
    isTextEntryActive:()=>c.textEntry,
    coRunUiActive:()=>c.coRun,
    shadow_get_display_mode:()=>c.displayMode,
    host_scene_surface:v=>surface.push(v),
    host_pad_block:v=>padBlock.push(v),
    host_get_module_metadata:id=>{metaReads++;
      if(metas[id]==='throw')throw new Error('ipc');return metas[id]||{};},
    debugLog(){},
  };
  vm.createContext(c);
  vm.runInContext(line('const SURFACE_CLAIM_BITS = { pads: 1, steps: 2 };   /* SCENE_SURF_PADS / SCENE_SURF_STEPS */'),c);
  vm.runInContext(line('let surfaceClaimCache = {};'),c);
  vm.runInContext(fn('moduleClaimedSurface'),c);
  vm.runInContext(fn('reconcilePadBlock'),c);
  vm.runInContext(line('let scenesPadsOwned = false;'),c);
  vm.runInContext(line('let moduleSurfaceOwned = 0;'),c);
  const tick=()=>vm.runInContext('reconcilePadBlock()',c);
  const openOwnUi=(id)=>{
    c.loadedModuleId=id;
    c.loadedModuleUi={tick(){},onMidiMessageInternal(){},onSurfaceClaimed:b=>claimedCalls.push(b)};
    c.view=VIEWS.COMPONENT_EDIT;
  };
  return {c,surface,padBlock,claimedCalls,metas,tick,openOwnUi,reads:()=>metaReads};
}

test('a module claiming pads gets the pad surface and pad_block while on screen',()=>{
  const h=harness();
  h.metas.jamchord={capabilities:{claims_surface:['pads']}};
  h.openOwnUi('jamchord');h.tick();
  assert.equal(h.surface.at(-1),1);
  assert.equal(h.padBlock.at(-1),1);
  assert.deepEqual(h.claimedCalls,[1],'the module is told once, to paint its pads');
});

test('pads and steps together set both bits',()=>{
  const h=harness();
  h.metas.seq={capabilities:{claims_surface:['pads','steps']}};
  h.openOwnUi('seq');h.tick();
  assert.equal(h.surface.at(-1),3);
});

test('steps only does not take the pads',()=>{
  const h=harness();
  h.metas.stepper={capabilities:{claims_surface:['steps']}};
  h.openOwnUi('stepper');h.tick();
  assert.equal(h.surface.at(-1),2);
  assert.notEqual(h.padBlock.at(-1),1,'claiming steps must not block pad presses');
});

test('a module that declares nothing keeps today\'s behaviour',()=>{
  const h=harness();
  h.metas.nine={capabilities:{}};
  h.openOwnUi('nine');h.tick();
  assert.equal(h.surface.at(-1),0,'no surface taken: Move keeps its pad LEDs');
  assert.equal(h.padBlock.length,0,'pad_block is left to the module itself, as before');
  assert.deepEqual(h.claimedCalls,[]);
});

test('leaving the module screen releases the surface (Move repaints)',()=>{
  const h=harness();
  h.metas.jamchord={capabilities:{claims_surface:['pads']}};
  h.openOwnUi('jamchord');h.tick();
  h.c.view=VIEWS.CHAIN_EDIT;h.tick();
  assert.equal(h.surface.at(-1),0);
  assert.equal(h.padBlock.at(-1),0);
});

test('display dismissed with the view unchanged releases the surface',()=>{
  const h=harness();
  h.metas.jamchord={capabilities:{claims_surface:['pads']}};
  h.openOwnUi('jamchord');h.tick();
  h.c.displayMode=0;h.tick();        // Track tap / Shift+Vol: view survives, screen does not
  assert.equal(h.surface.at(-1),0);
});

test('co-run never hands the surface to a module screen',()=>{
  const h=harness();
  h.metas.jamchord={capabilities:{claims_surface:['pads']}};
  h.openOwnUi('jamchord');h.c.coRun=true;h.tick();
  assert.equal(h.surface.at(-1),0);
});

test('coming back to the screen tells the module to repaint again',()=>{
  const h=harness();
  h.metas.jamchord={capabilities:{claims_surface:['pads']}};
  h.openOwnUi('jamchord');h.tick();
  h.c.displayMode=0;h.tick();
  h.c.displayMode=1;h.tick();
  assert.deepEqual(h.claimedCalls,[1,1]);
  h.tick();h.tick();
  assert.deepEqual(h.claimedCalls,[1,1],'restating an unchanged claim does not repaint');
});

test('the Scenes screen still takes both surfaces',()=>{
  const h=harness();
  h.c.view=VIEWS.SCENES;h.tick();
  assert.equal(h.surface.at(-1),3);
  assert.equal(h.padBlock.at(-1),1);
  assert.equal(h.c.scenePaints,1);
});

test('unknown surface names are ignored, known ones kept',()=>{
  const h=harness();
  h.metas.odd={capabilities:{claims_surface:['pads','knobs',42]}};
  h.openOwnUi('odd');h.tick();
  assert.equal(h.surface.at(-1),1);
});

test('the metadata read is cached, but a throw is not',()=>{
  const h=harness();
  h.metas.flaky='throw';
  h.openOwnUi('flaky');h.tick();
  assert.equal(h.surface.at(-1),0);
  h.metas.flaky={capabilities:{claims_surface:['pads']}};
  h.tick();
  assert.equal(h.surface.at(-1),1,'a failed read is asked again next tick');
  const n=h.reads();h.tick();h.tick();
  assert.equal(h.reads(),n,'an answered read is cached');
});

test('the on-screen keyboard still owns pad_block while it is up',()=>{
  const h=harness();
  h.metas.jamchord={capabilities:{claims_surface:['pads']}};
  h.openOwnUi('jamchord');h.c.textEntry=true;h.tick();
  assert.equal(h.surface.length,0,'reconcile skips while a keyboard is up');
  assert.equal(h.padBlock.length,0);
});
