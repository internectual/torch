import * as THREE from 'three';

const asset = (kind, file) => `/matrix/${kind}/${file.split('/').map(encodeURIComponent).join('/')}`;
const validVec = (p) => Array.isArray(p) && p.length === 3 && p.every(Number.isFinite);
const fetchAs = async (url, fn) => {
  const response = await fetch(url);
  if (!response.ok) throw new Error(`Missing MATRIX asset: ${url}`);
  return response[fn]();
};
export function terrainLayers(buffer) {
  const bytes = new Uint8Array(buffer);
  const count = 256 * 256;
  if (bytes.length < 1 + 3 * count + 8) throw new Error('Bad stock terrain');
  let cursor = 1 + 3 * count;
  const names = [];
  for (let i = 0; i < 8; i++) {
    const length = bytes[cursor++];
    if (length) names.push(new TextDecoder().decode(bytes.subarray(cursor, cursor + length)));
    cursor += length;
  }
  const weights = names.map((_, i) => bytes.subarray(cursor+i*count, cursor+(i+1)*count));
  return { heights: new Uint16Array(buffer.slice(1, 1+count*2)), names, weights };
}

export function matrixView(state, viewer) {
  if (!state?.matrix_environment) return null;
  return viewer?.observer ? viewer.matrix_environment || null : state.matrix_environment;
}

export function createMatrixWorld(scene) {
  const group = new THREE.Group();
  scene.add(group);
  let cutGroup = null, sky = null, ground = null, particles = null, reticle = null, bolt = null;
  let token = 0, cutKey = '', terrainFile = null, skyFile = null, current = null;
  let groundPromise = null, skyGeneration = 0, terrainGeneration = 0;
  const meshes = new Map();
  const loader = new THREE.TextureLoader();
  const textures = new Map();
  const originalBg = scene.background, originalFog = scene.fog;
  const light = new THREE.DirectionalLight(0xfff0da, 1.9);
  const ambient = new THREE.AmbientLight(0xd8e7ff, 1.15);
  group.add(light, ambient);
  const texture = (file) => {
    if (!textures.has(file)) textures.set(file, loader.loadAsync(asset('texture', file)).then(t => {
      t.colorSpace = THREE.SRGBColorSpace;
      return t;
    }).catch(() => null));
    return textures.get(file);
  };
  const shaded = (color, opts = {}) => new THREE.MeshLambertMaterial({ color, ...opts });
  const release = (object) => {
    if (!object) return;
    object.removeFromParent();
    object.traverse(o => {
      if (!o.userData.sharedGeometry) o.geometry?.dispose();
      for (const m of Array.isArray(o.material) ? o.material : [o.material]) m?.dispose();
    });
  };
  const loadGeometry = (file) => {
    if (!meshes.has(file)) meshes.set(file, fetchAs(asset('mesh', file), 'arrayBuffer').then(buffer => {
      const g = new THREE.BufferGeometry();
      g.setAttribute('position', new THREE.BufferAttribute(new Float32Array(buffer), 3));
      g.computeVertexNormals();
      const p=g.attributes.position, n=g.attributes.normal, uv=new Float32Array(p.count*2);
      const floor=[],wall=[];
      for(let i=0;i<p.count;i+=3){
        const top=Math.abs(n.getZ(i))>.72;
        const xWall=Math.abs(n.getX(i))>Math.abs(n.getY(i));
        (top?floor:wall).push(i,i+1,i+2);
        for(let j=i;j<i+3;j++){
          uv[j*2]=(top||!xWall?p.getX(j):p.getY(j))/4;
          uv[j*2+1]=(top?p.getY(j):p.getZ(j))/4;
        }
      }
      g.setAttribute('uv',new THREE.BufferAttribute(uv,2));
      g.setIndex([...floor,...wall]);g.addGroup(0,floor.length,0);g.addGroup(floor.length,wall.length,1);
      return g;
    }).catch(() => null));
    return meshes.get(file);
  };
  async function buildTerrain(file, generation) {
    const { heights, names, weights } = terrainLayers(await fetchAs(asset('terrain', file), 'arrayBuffer'));
    // A complete 2048 m tile, including its shared wrap seam, using the retail
    // alternating triangle split. The same mesh is instanced around the tile.
    const n = 257, pos = new Float32Array(n*n*3), uv = new Float32Array(n*n*2);
    const idx = new Uint32Array(256*256*6);
    let k=0;
    for (let y=0;y<n;y++) for (let x=0;x<n;x++) {
      const i=y*n+x, z=heights[(y&255)*256+(x&255)]/32;
      pos.set([x*8-1024,y*8-1024,z],i*3); uv.set([x/256,1-y/256],i*2);
      if (x<256 && y<256) {
        const b=i+1,c=i+n,d=c+1;
        idx.set((x^y)&1 ? [i,b,c,b,d,c] : [i,b,d,i,d,c],k);k+=6;
      }
    }
    const g=new THREE.BufferGeometry();
    g.setAttribute('position',new THREE.BufferAttribute(pos,3));g.setAttribute('uv',new THREE.BufferAttribute(uv,2));
    g.setIndex(new THREE.BufferAttribute(idx,1));g.computeVertexNormals();
    const layerTextures = await Promise.all(names.map(name => texture('terrain/'+name.replace(/^terrain\./i,'')+'.png')));
    if (generation !== terrainGeneration) { g.dispose(); return null; }
    const tiles = layerTextures.map(t => {
      if (!t?.image) return null;
      const pc=document.createElement('canvas');pc.width=pc.height=64;
      const ctx=pc.getContext('2d',{willReadFrequently:true});ctx.drawImage(t.image,0,0,64,64);
      return ctx.getImageData(0,0,64,64).data;
    });
    const texCanvas=document.createElement('canvas');texCanvas.width=texCanvas.height=512;
    const ctx=texCanvas.getContext('2d'), im=ctx.createImageData(512,512);
    for (let y=0;y<512;y++) for (let x=0;x<512;x++) {
      const point=(y>>1)*256+(x>>1), at=4*(y*512+x), texel=4*((y*2%64)*64+(x*2%64));
      let r=0,g=0,b=0,total=0;
      for (let layer=0;layer<weights.length;layer++) {
        const pixel=tiles[layer], w=weights[layer][point] || 0;
        if (!pixel || !w) continue;
        r+=pixel[texel]*w;g+=pixel[texel+1]*w;b+=pixel[texel+2]*w;total+=w;
      }
      if (total) { im.data[at]=r/total*1.18+10;im.data[at+1]=g/total*1.18+10;im.data[at+2]=b/total*1.18+10; }
      else { im.data[at]=90;im.data[at+1]=103;im.data[at+2]=82; }
      im.data[at+3]=255;
    }
    ctx.putImageData(im,0,0);
    const map=new THREE.CanvasTexture(texCanvas);map.colorSpace=THREE.SRGBColorSpace;
    const mat=shaded(0xffffff,{map});
    const tile=new THREE.InstancedMesh(g,mat,9);
    let i=0;
    for (let y=-1;y<=1;y++)for(let x=-1;x<=1;x++)tile.setMatrixAt(i++,new THREE.Matrix4().makeTranslation(x*2048,y*2048,0));
    tile.userData.terrainMap=map;
    return tile;
  }
  function changeTerrain(file) {
    if (terrainFile === file) return groundPromise;
    terrainFile = file;
    const id = ++terrainGeneration;
    if (ground) { ground.userData.terrainMap.dispose();release(ground);ground=null; }
    groundPromise = file ? buildTerrain(file,id).then(tile => {
      if (!tile) return;
      ground=tile;group.add(tile);
    }).catch(console.warn) : Promise.resolve();
    return groundPromise;
  }
  async function changeSky(file, solid) {
    const key = solid ? 'solid' : file;
    if (key === skyFile) return;
    skyFile = key;
    const id = ++skyGeneration;
    release(sky);sky=null;
    if (!file || solid) return;
    try {
      const text=await fetchAs(asset('sky',file),'text');
      const paths=text.trim().split(/\r?\n/).slice(0,5).map(path=>path.trim().replace(/starrynite_v2_LT$/i,'starrynite_v2_LF')+'.png');
      const faces=await Promise.all(paths.map(texture));
      if (id !== skyGeneration || faces.length !== 5) return;
      // The stock Linux client clips the sky walls at eye level. Keep its
      // upright face order and mirror U like the engine's sky face mapping.
      sky=new THREE.Group();
      const r=3000;
      const directions=[[0,1,1,0],[1,0,0,-1],[0,-1,-1,0],[-1,0,0,1]];
      const addFace=(vertices, uv, image) => {
        const g=new THREE.BufferGeometry();
        g.setAttribute('position',new THREE.Float32BufferAttribute(vertices,3));
        g.setAttribute('uv',new THREE.Float32BufferAttribute(uv,2));
        g.setIndex([0,1,2,0,2,3]);
        const m=new THREE.MeshBasicMaterial({color:image?0xffffff:0x96a6c7,map:image,
          side:THREE.DoubleSide,fog:false,depthWrite:false});
        const panel=new THREE.Mesh(g,m);
        panel.renderOrder=-100;panel.frustumCulled=false;sky.add(panel);
      };
      directions.forEach(([x,y,rx,ry],i)=>{
        addFace([(x-rx)*r,(y-ry)*r,0,(x+rx)*r,(y+ry)*r,0,
          (x+rx)*r,(y+ry)*r,r,(x-rx)*r,(y-ry)*r,r],
          [1,.5,0,.5,0,1,1,1],faces[i]);
      });
      addFace([-r,-r,r,r,-r,r,r,r,r,-r,r,r],[1,0,0,0,0,1,1,1],faces[4]);
      group.add(sky);
    } catch(e) { console.warn(e); }
  }
  function stageObjects(env) {
    const id=++token;
    release(cutGroup);cutGroup=new THREE.Group();group.add(cutGroup);
    const target=cutGroup;
    const objects=[...(env.layout||[{file:'pplat4.dif',pos:env.platform,scale:[2,3,1]}]),...(env.props||[])];
    for (const row of objects) {
      const authored=Array.isArray(row.matrix) && row.matrix.length===16 && row.matrix.every(Number.isFinite);
      if (!authored && !validVec(row.pos)) continue;
      loadGeometry(row.file).then(geo => {
      if (id !== token || !geo) return;
      const mats=[shaded(0x9b8471,{side:THREE.DoubleSide}),shaded(0x8a7766,{side:THREE.DoubleSide})];
      const mesh=new THREE.Mesh(geo,mats);
      const face=row.file==='xbunk1.dif'?'badlands/bd_ewal02.png':
        row.file==='bbunk1.dif'?'lush/be_ewal01b.png':'desert/cp_ewal01.png';
      [row.file.startsWith('p')?'desert/cp_iflo01.png':face,face].forEach((name,i)=>{
        texture(name).then(t=>{
          if(id!==token || !t) return;
          t.wrapS=t.wrapT=THREE.RepeatWrapping; t.needsUpdate=true;
          mats[i].map=t;mats[i].color.set(0xffffff);mats[i].needsUpdate=true;
        });
      });
      mesh.userData.sharedGeometry=true;
      if (authored) {
        mesh.matrixAutoUpdate=false; mesh.matrix.set(...row.matrix);
        if (row.scale) mesh.matrix.scale(new THREE.Vector3(...row.scale));
      } else {
        mesh.position.set(...row.pos); if(row.scale) mesh.scale.set(...row.scale);
        mesh.rotation.z=-(row.angle||0)*Math.PI/180;
      }
      target.add(mesh);
      });
    }
    for (const bowl of env.basins||[]) {
      const [x0,y0,x1,y1]=bowl.rect||[];
      if (![x0,y0,x1,y1,bowl.height].every(Number.isFinite) || x1<=x0 || y1<=y0) continue;
      const lava=bowl.kind==='lava';
      const mat=shaded(lava?0xff6d27:0x508297,{side:THREE.DoubleSide,transparent:!lava,opacity:lava?1:.70,depthWrite:lava});
      const plane=new THREE.Mesh(new THREE.PlaneGeometry(x1-x0,y1-y0),mat);
      plane.position.set((x0+x1)/2,(y0+y1)/2,bowl.height); target.add(plane);
      texture(lava?'liquidTiles/Lava.png':'liquidTiles/AlgaeWater.png').then(t=>{
        if(id!==token || !t) return;
        mat.map=t;mat.needsUpdate=true;
        const uv=plane.geometry.attributes.uv;
        // Keep texture detail with larger lakes (shared texture state stays unchanged).
        t.wrapS=t.wrapT=THREE.RepeatWrapping;t.needsUpdate=true;
        for(let i=0;i<uv.count;i++)uv.setXY(i,uv.getX(i)*(x1-x0)/35,uv.getY(i)*(y1-y0)/35);
        uv.needsUpdate=true;
      });
    }
  }
  const marker=new THREE.Mesh(new THREE.RingGeometry(1.6,2.0,36),new THREE.MeshBasicMaterial({color:0xff3020,side:THREE.DoubleSide}));
  marker.visible=false;group.add(marker);reticle=marker;
  const precip=new Float32Array(520*3);
  const rainGeo=new THREE.BufferGeometry();rainGeo.setAttribute('position',new THREE.BufferAttribute(precip,3));
  particles=new THREE.Points(rainGeo,new THREE.PointsMaterial({color:0xc3dcff,size:1,opacity:.75,transparent:true,depthWrite:false}));
  particles.frustumCulled=false;group.add(particles);
  const boltGeo=new THREE.BufferGeometry().setFromPoints(Array.from({length:13},()=>new THREE.Vector3()));
  bolt=new THREE.Line(boltGeo,new THREE.LineBasicMaterial({color:0xeaf6ff,transparent:true}));
  bolt.frustumCulled=false;group.add(bolt);

  function update(env,v,camera,command,terrainMode) {
    group.visible=Boolean(env);
    if (!env) {
      if (current) {scene.background=originalBg;scene.fog=originalFog;current=null;cutKey='';++token;release(cutGroup);cutGroup=null;changeTerrain('');changeSky('',true);}
      return;
    }
    current=env;
    const key=JSON.stringify([env.platform,env.layout,env.props,env.basins]);
    if (key!==cutKey) {cutKey=key;stageObjects(env);}
    if (terrainFile!==env.terrain_file) changeTerrain(env.terrain_file);
    if (skyFile!==(env.sky==='solid'?'solid':env.sky_file)) changeSky(env.sky_file,env.sky==='solid');
    const fog=env.weather==='fog' && !v?.matrix_command_map && !command;
    const rgb=env.horizon_rgb;
    const bg=Array.isArray(rgb) && rgb.length===3 && rgb.every(x=>Number.isInteger(x) && x>=0 && x<=255)
      ? (rgb[0]<<16)|(rgb[1]<<8)|rgb[2] : env.sky==='solid'?0x245236:0x96a6c7;
    if (scene.background===originalBg || scene.background.getHex()!==bg) scene.background=new THREE.Color(bg);
    if (scene.fog===originalFog || scene.fog.near!==(fog?120:1400)) scene.fog=new THREE.Fog(bg,fog?120:1400,fog?440:1500);
    else if (scene.fog.color.getHex()!==bg) scene.fog.color.setHex(bg);
    if (sky) {sky.visible=!command;sky.position.copy(camera.position);}
    const dusk=env.sun==='dusk';
    light.color.setHex(dusk?0xff7848:0xfff4e3);
    light.position.set(...(dusk?[.91,-.25,.33]:[-.3,-.3,.9]));
    ambient.intensity=dusk?1.45:1.95;
    if (ground) {
      ground.visible = command || terrainMode !== 'off';
      ground.material.wireframe = !command && terrainMode === 'wire';
    }
    reticle.visible=!command && validVec(v?.sight_hit);
    if(reticle.visible) {
      const n=new THREE.Vector3(...(validVec(v.sight_normal)?v.sight_normal:[0,0,1]));
      reticle.position.set(...v.sight_hit).addScaledVector(n,.12);
      reticle.scale.setScalar(THREE.MathUtils.clamp(camera.position.distanceTo(reticle.position)*.010,.12,2.4));
      reticle.quaternion.setFromUnitVectors(new THREE.Vector3(0,0,1),n);
    }
    const snow=env.weather==='snow', rain=env.weather==='rain'||env.weather==='storm';
    particles.visible=!command&&(snow||rain);
    if(particles.visible) {
      particles.material.size=snow?.9:.40;
      particles.material.color.setHex(snow?0xffffff:0xaecbfa);
      const t=performance.now()/1000, center=camera.position;
      for(let i=0;i<precip.length/3;i++){
        precip[i*3]=center.x + ((i*47.31+t*(snow?2:7))%210)-105;
        precip[i*3+1]=center.y+((i*53.77+t*3)%210)-105;
        precip[i*3+2]=center.z+85-((i*17.41+t*(snow?11:64))%170);
      }
      rainGeo.attributes.position.needsUpdate=true;
    }
    bolt.visible=!command && validVec(v?.matrix_strike) && v.matrix_strike_age<1.3;
    if(bolt.visible){
      const [x,y,z]=v.matrix_strike;
      for(let i=0;i<13;i++) boltGeo.attributes.position.setXYZ(i,x+(i?Math.cos(i*17+x)*10:0),y+(i?Math.sin(i*9)*8:0),z+i*49);
      boltGeo.attributes.position.needsUpdate=true;bolt.material.opacity=1-v.matrix_strike_age/1.4;
    }
  }
  return { update };
}
