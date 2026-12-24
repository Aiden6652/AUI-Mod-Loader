#!/usr/bin/env python3
# [R243] 从 PC GameAssembly.dll 配套 global-metadata.dat 与 iOS UnityFramework 配套
# global-metadata.dat 生成 (类型, PC token) -> iOS token 精确映射表 pc_to_ios_token.bin。
# 两端同为 Unity 2022.3.44f1 (c3ae09b9f03c) / IL2CPP metadata v31。
# 格式: 重复 [uint32 pcToken][uint32 iosToken][uint16 typeNameLen][utf8 typeName]
import struct, sys
from collections import defaultdict, Counter
SEC=['stringLiteral','stringLiteralData','string','events','properties','methods','parameterDefaultValues','fieldDefaultValues','fieldAndParameterDefaultValueData','fieldMarshaledSizes','parameters','fields','genericParameters','genericParameterConstraints','genericContainers','nestedTypes','interfaces','vtableMethods','interfaceOffsets','typeDefinitions','rgctxEntries','images','assemblies']

def load(path):
    b=open(path,'rb').read()
    ver,=struct.unpack_from('<i',b,4)
    assert ver==31, f'{path}: metadata v{ver} (need 31)'
    sec={n:struct.unpack_from('<ii',b,8+i*8) for i,n in enumerate(SEC)}
    so,ss=sec['string']; strs=b[so:so+ss]
    def s(i): return strs[i:strs.find(b'\0',i)].decode('utf-8','replace')
    to,ts=sec['typeDefinitions']; types=[]
    for i in range(ts//88):
        ni,nsi=struct.unpack_from('<II',b,to+i*88)
        types.append((s(nsi)+'.'+s(ni)) if s(nsi) else s(ni))
    mo,ms=sec['methods']; methods=[]
    for i in range(ms//36):
        ni,dt,rt,rpt,ps,gc,token,flags,iflags,slot,pcount=struct.unpack_from('<6iI4H',b,mo+i*36)
        methods.append((i,s(ni),types[dt],token,pcount,flags))
    return types,methods

def build(out_path, pc_meta, ios_meta):
    pc_t,pc_m=load(pc_meta); ios_t,ios_m=load(ios_meta)
    d=json.load(open('pc_to_ios_token_map.json'))['map'] if False else None
    # 1) 1:1 精确匹配 (type,name,pcount,flags)
    pck=defaultdict(list); iosk=defaultdict(list)
    for i,name,t,tok,pc,fl in pc_m: pck[(t,name,pc,fl)].append(tok)
    for i,name,t,tok,pc,fl in ios_m: iosk[(t,name,pc,fl)].append(tok)
    exact={}; bytype=defaultdict(Counter)
    for k in sorted(set(pck)&set(iosk)):
        if len(pck[k])==1 and len(iosk[k])==1:
            exact[(k[0],pck[k][0])]=iosk[k][0]
            bytype[k[0]][pck[k][0]-iosk[k][0]]+=1
    ios_tokens_by_type=defaultdict(set)
    for i,name,t,tok,pc,fl in ios_m: ios_tokens_by_type[t].add(tok)
    # 2) 重载歧义: 同类型 token delta 众数
    added=0
    for i,name,t,tok,pc,fl in pc_m:
        k=(t,tok)
        if k in exact: continue
        kk=(t,name,pc,fl)
        if len(pck[kk])>1 and len(iosk[kk])>1 and bytype[t]:
            cand=tok-sorted(bytype[t].items(), key=lambda kv:(-kv[1], kv[0]))[0][0]
            if cand in ios_tokens_by_type[t]: exact[k]=cand; added+=1
    # 3) 同值保留
    same=0
    for i,name,t,tok,pc,fl in pc_m:
        if (t,tok) in exact: continue
        if tok in ios_tokens_by_type[t]: exact[(t,tok)]=tok; same+=1
    with open(out_path,'wb') as f:
        for (t,pc),ios in sorted(exact.items()):
            tb=t.encode('utf-8')
            f.write(struct.pack('<IIH',pc,ios,len(tb))+tb)
    print(f'[R243] {len(exact)} 条映射 (1:1={len(exact)-added-same} delta={added} same={same}) -> {out_path}')

if __name__=='__main__':
    build(sys.argv[1], sys.argv[2], sys.argv[3])
