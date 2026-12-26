"""An invented little town as OSM PBF, to test Mapmaker: python tools/test_town.py OUT.osm.pbf [LAT LON]"""
import struct,sys,zlib,random
def vi(n):
    o=b''
    while True:
        b=n&127; n>>=7
        if n: o+=bytes([b|128])
        else: return o+bytes([b])
zz=lambda n:(n<<1)^(n>>63)
def f(n,v): return vi(n<<3|2)+vi(len(v))+v if isinstance(v,bytes) else vi(n<<3)+vi(v)
packed=lambda n,l,s=False: f(n,b''.join(vi(zz(x) if s else x) for x in l))
def blob(t,d):
    b=f(2,len(d))+f(3,zlib.compress(d)); h=f(1,t.encode())+f(3,len(b)); return struct.pack('>I',len(h))+h+b
out=sys.argv[1]; LAT,LON=map(float,sys.argv[2:4]) if len(sys.argv)>3 else (47.0245,28.8325); random.seed(3)
S=[b'']; ix={}
def st(s):
    if s not in ix: ix[s]=len(S); S.append(s.encode())
    return ix[s]
nodes=[]; ways=[]; g={}
def node(x,y,**t): nodes.append((len(nodes)+1,round((LAT+y*.0009)*1e7),round((LON+x*.0013)*1e7),t)); return len(nodes)
def way(refs,**t): ways.append((len(ways)+1,refs,t))
def at(x,y):
    if (x,y) not in g: g[x,y]=node(x,y)
    return g[x,y]
R=range(-10,11)
for i in R:
    k=('primary' if i==0 else 'secondary' if i%5==0 else 'residential')
    way([at(x,i) for x in R],highway=k,name=f'East Street {i+11}',maxspeed='50'); way([at(i,y) for y in R],highway=k,name=f'North Street {i+11}',maxspeed='50')
def area(x0,y0,x1,y1,**t): a=[node(x0,y0),node(x1,y0),node(x1,y1),node(x0,y1)]; way(a+a[:1],**t)
for x in range(-10,10):
    for y in range(-10,10):
        if 2<=x<4 and 2<=y<4: continue
        if -5<=x<-2 and 1<=y<3: continue
        for a in (.12,.55):
            for b in (.15,.58): area(x+a,y+b,x+a+.3,y+b+.25,building='yes',**{'addr:housenumber':str(random.randrange(1,99)),'addr:street':f'East Street {y+11}'})
area(2.1,2.1,3.9,3.9,leisure='park',name='Town Park'); area(-4.9,1.1,-2.1,2.9,natural='water',name='Little Lake')
node(.2,.2,amenity='fuel',name='Test Fuel'); node(1.3,-.3,amenity='parking'); node(-1.4,.4,amenity='restaurant',name='Test Kitchen'); node(0,0,place='town',name='Synkit Town',population='20000')
for k in (nodes+[]): [ (st(a),st(b)) for a,b in k[3].items()]
kv=[]; ids=[]; la=[]; lo=[]; p=(0,0,0)
for i,a,o,t in nodes:
    ids.append(i-p[0]); la.append(a-p[1]); lo.append(o-p[2]); p=(i,a,o)
    for k,v in t.items(): kv+=[st(k),st(v)]
    kv.append(0)
dense=packed(1,ids,1)+packed(8,la,1)+packed(9,lo,1)+packed(10,kv)
ws=b''
for i,r,t in ways: ws+=f(3,f(1,i)+packed(2,[st(k) for k in t])+packed(3,[st(v) for v in t.values()])+packed(8,[b-a for a,b in zip([0]+r,r)],1))
tab=f(1,b''.join(f(1,s) for s in S))
box=f(1,zz(round((LON-.014)*1e9)))+f(2,zz(round((LON+.014)*1e9)))+f(3,zz(round((LAT+.01)*1e9)))+f(4,zz(round((LAT-.01)*1e9)))
open(out,'wb').write(blob('OSMHeader',f(1,box)+f(4,b'OsmSchema-V0.6')+f(4,b'DenseNodes'))+blob('OSMData',tab+f(2,f(2,dense)))+blob('OSMData',tab+f(2,ws)))
print(len(nodes),'nodes',len(ways),'ways')
