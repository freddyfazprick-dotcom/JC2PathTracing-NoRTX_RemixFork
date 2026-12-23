"""Runs the JC2FX effect shaders on a frame captured with F11, on any Vulkan device, and writes the finished picture.

offline_frame.py <hlsl> <capture.txt> <scene_rgba8.raw> <depth_r32f.raw> <out.png> [frames=8] [key=value ...]
Keys: cbN=value sets float N of the constants, sunuv=x,y puts the sun at a point of the picture, sun=x,y,z and suncol=r,g,b set it
directly, look=a,b,c and film=a,b,c set the look constants of captures that lack them.
Needs slangpy, numpy and Pillow. VK_ICD_FILENAMES picks a software driver such as lavapipe, so no GPU is needed.
Captures hold game pictures and must not be committed. The camera stands still, so this does not test motion.
"""
import sys, time, os
import numpy as np, slangpy as spy
from PIL import Image
hlsl,txt,scn,dep,out=sys.argv[1:6]; frames=8; kv={}
for a in sys.argv[6:]:
    if '=' in a: k,v=a.split('=',1); kv[k]=v
    else: frames=int(a)
lines=open(txt).read().split('\n'); W=int(lines[0].split()[1]); H=int(lines[1].split()[1])
c=[]
for l in lines[lines.index('constants')+1:]: c+= [float(x) for x in l.split()]
cb=np.zeros(int(kv.get('ncb',352)),'f4'); cb[:len(c)]=c[:len(cb)]
ax=np.array([cb[36+4*i:39+4*i] for i in range(3)]); pos=np.array([cb[39+4*i] for i in range(3)])
if kv.get('sun'):   # world direction toward the sun
    s=np.array([float(x) for x in kv['sun'].split(',')]); s/=np.linalg.norm(s); cb[48:51]=ax@s; cb[51]=1
if kv.get('sunuv'):
    x,y=[float(q) for q in kv['sunuv'].split(',')]; v=np.array([(2*x-1)*cb[8]*cb[9],(1-2*y)*cb[8],1.]); cb[48:51]=v/np.linalg.norm(v); cb[51]=1
if kv.get('suncol'): cb[52:55]=[float(x) for x in kv['suncol'].split(',')]
th,asp,near=cb[8],cb[9],cb[10]
# still camera: last frame's view-projection is this frame's (row vectors: clip = p * VP)
vp=np.zeros((4,4))
for i in range(3):
    vp[i]=[ax[0][i]/(th*asp),ax[1][i]/th,0,ax[2][i]]
vp[3]=[-(ax[0]@pos)/(th*asp),-(ax[1]@pos)/th,near,-(ax[2]@pos)]
havecam=abs(np.linalg.norm(ax[0])-1)<1e-2
if havecam: cb[56:72]=vp.reshape(-1); cb[72]=1; cb[84]=1
for k,v in kv.items():
    if k.startswith('cb'): cb[int(k[2:])]=float(v)
if len(c)<96 or 'look' in kv or 'film' in kv:
    cb[92:95]=[float(x) for x in kv.get('film','1,.7,.75').split(',')]
    cb[88:91]=[float(x) for x in kv.get('look','1.2,1,.15').split(',')]
    cb[91]=float(ax[0][1]*cb[48]+ax[1][1]*cb[49]+ax[2][1]*cb[50]) if cb[51]>.5 else 0
    if cb[51]<=.5: cb[88]*=.25
d=spy.Device(type=spy.DeviceType.vulkan,enable_debug_layers=False)
import re
src=re.sub(r'\s*:\s*register\(\w+\)','',open(hlsl).read())
src=re.sub(r'^(VSOut FullscreenVS\()',r'[shader("vertex")] \1',src,flags=re.M)
src=re.sub(r'^((?:float4|MRT\d) (?:PS_\w+)\(float4 vpos : SV_Position)',r'[shader("pixel")] \1',src,flags=re.M)
sess=d.slang_session
m=sess.load_module_from_source('fx',src)
F=spy.Format; f16=F.rgba16_float
fs=lambda n: m.entry_point(n)
rs=spy.ResourceState
def tex(w,h,fmt,mips=1): return d.create_texture(width=w,height=h,format=fmt,mip_count=mips,usage=spy.TextureUsage.shader_resource|spy.TextureUsage.render_target|spy.TextureUsage.copy_destination|spy.TextureUsage.copy_source|spy.TextureUsage.unordered_access if fmt!=F.rgba8_unorm else spy.TextureUsage.shader_resource|spy.TextureUsage.render_target|spy.TextureUsage.copy_destination|spy.TextureUsage.copy_source)
sP=d.create_sampler(min_filter=spy.TextureFilteringMode.point,mag_filter=spy.TextureFilteringMode.point,mip_filter=spy.TextureFilteringMode.point,address_u=spy.TextureAddressingMode.clamp_to_edge,address_v=spy.TextureAddressingMode.clamp_to_edge)
sL=d.create_sampler(address_u=spy.TextureAddressingMode.clamp_to_edge,address_v=spy.TextureAddressingMode.clamp_to_edge)
pipes={}
times={}
def run(name,rts,srvs):
    key=(name,tuple(str(r.format) for r in rts))
    if key not in pipes:
        prog=d.create_render_pipeline(program=sess.link_program([m],[fs('FullscreenVS'),fs(name)]),input_layout=None,primitive_topology=spy.PrimitiveTopology.triangle_list,targets=[{'format':r.format} for r in rts])
        pipes[key]=prog
    t=time.time(); e=d.create_command_encoder()
    with e.begin_render_pass({'color_attachments':[{'view':r.create_view(mip=0,mip_count=1),'load_op':spy.LoadOp.load} for r in rts]}) as p:
        so=p.bind_pipeline(pipes[key]); cur=spy.ShaderCursor(so)
        for i in range(10):
            n='tLut' if i==7 else 't%d'%i
            if n=='tLut': continue
            if i>=len(srvs): continue
            s=srvs[i] if srvs[i] is not None else black
            if cur.has_field(n): cur[n]=s
        cur['tLut']=lut; cur['sPoint']=sP; cur['sLinear']=sL
        cur['P'].dereference().set_data(cb)
        p.set_render_state({'viewports':[spy.Viewport.from_size(rts[0].width,rts[0].height)],'scissor_rects':[spy.ScissorRect.from_size(rts[0].width,rts[0].height)]})
        p.draw({'vertex_count':3})
    d.submit_command_buffer(e.finish()); d.wait(); times[name]=times.get(name,0)+time.time()-t
def mips(t):
    e=d.create_command_encoder(); e.generate_mips(t); d.submit_command_buffer(e.finish())
black=tex(4,4,f16); black.copy_from_numpy(np.zeros((4,4,4),'f2'))
lut=d.create_texture(type=spy.TextureType.texture_3d,width=2,height=2,depth=2,format=F.rgba8_unorm,usage=spy.TextureUsage.shader_resource)
scene=tex(W,H,F.rgba8_unorm); scene.copy_from_numpy(np.fromfile(scn,'u1').reshape(H,W,4))
depth=tex(W,H,F.r32_float); depth.copy_from_numpy(np.fromfile(dep,'f4').reshape(H,W))
hw,hh=W//2,H//2
T={}
def R(n,w,h,fmt=f16,m=1):
    if n not in T:
        T[n]=tex(w,h,fmt,m); T[n].clear() if hasattr(T[n],'clear') else None
        e=d.create_command_encoder(); e.clear_texture_float(T[n],clear_value=spy.float4(0,0,0,0)); d.submit_command_buffer(e.finish())
    return T[n]
H2=lambda n,m=1: R(n,hw,hh,f16,m)

def frame(f):
    nd,rad=H2('nd'),H2('rad',5); rw=(hw+1)//2; c,p=f&1,1-(f&1); hs=lambda n,k: H2(n+str(k))
    run('PS_Prepare',[nd,rad],[depth,scene,hs('gi',p)]); mips(rad)
    gr,br,rr=R('giraw',rw,hh),R('bentraw',rw,hh),R('reflraw',rw,hh)
    run('PS_TraceGI',[gr,br],[nd,rad]); run('PS_TraceRefl',[rr],[nd,rad])
    acc=[hs(n,c) for n in ('gi','refl','meta','bent')]
    run('PS_Temporal',acc,[gr,rr,nd,hs('gi',p),hs('refl',p),hs('meta',p),rad,None,br,hs('bent',p)])
    run('PS_Den1',[H2('dena')],[acc[0],nd,acc[2]]); run('PS_Den2',[H2('denb')],[T['dena'],nd,acc[2]])
    li=R('light',W//8,H//8,f16,5); run('PS_Light',[li],[nd,rad]); mips(li)
    A=[R('ad0',3,1,F.rgba32_float),R('ad1',3,1,F.rgba32_float)]
    hdr=R('hdr',W,H); gl=H2('glare',10)
    run('PS_Composite',[hdr],[scene,T['denb'],acc[1],nd,depth,acc[3],A[p],None,li])
    run('PS_Prefilter',[gl],[hdr]); mips(gl)
    run('PS_Adapt',[A[c]],[gl,A[p],hdr,depth]); sh=R('shaft',hw,hh); run('PS_Shafts',[sh],[gl,A[c],depth])
    le=R('lens',W//4,H//4); run('PS_Lens',[le],[gl])
    ldr=R('ldr',W,H,F.rgba8_unorm); run('PS_Final',[ldr],[hdr,gl,A[c],depth,sh,le])
    ht=[R('h0',W,H,F.rgba8_unorm),R('h1',W,H,F.rgba8_unorm)]; o=R('out',W,H,F.rgba8_unorm)
    run('PS_AA',[o,ht[c]],[ldr,depth,ht[p]]); return o

for f in range(frames):
    cb[16]=2000+f if f else 1; cb[28]=0.016 if f else .2
    final=frame(f)
img=final.to_numpy()
img=np.clip(img[...,:3],0,1)*255 if img.dtype!=np.uint8 else img[...,:3]
Image.fromarray(img.astype('u1')).save(out)
for n in (T if os.environ.get('STAT') else []):
    a=T[n].to_numpy(); a=np.nan_to_num(a.astype('f4')); print(n,a.shape,a.reshape(-1,a.shape[-1] if a.ndim>2 else 1).mean(0))
if kv.get('dump'):
    for n in kv['dump'].split(','): np.save(out+'.'+n+'.npy',T[n].to_numpy())
print(os.path.basename(out),{k:round(v/frames*1000) for k,v in times.items()},'ms/frame (CPU)')

sys.stdout.flush(); os._exit(0)
