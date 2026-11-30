import sys, pefile, hashlib
for p in sys.argv[1:]:
    d=open(p,'rb').read(); pe=pefile.PE(data=d)
    print("=====",p, "sha1", hashlib.sha1(d).hexdigest())
    fh=pe.FILE_HEADER; oh=pe.OPTIONAL_HEADER
    print("timestamp", fh.TimeDateStamp, "imagebase %x entry %x"%(oh.ImageBase, oh.AddressOfEntryPoint), "linker %d.%d"%(oh.MajorLinkerVersion,oh.MinorLinkerVersion))
    for s in pe.sections:
        print("  %-8s va=%08x vsz=%08x raw=%08x ent=%.2f"%(s.Name.rstrip(b'\0').decode(errors='replace'),s.VirtualAddress,s.Misc_VirtualSize,s.SizeOfRawData,s.get_entropy()))
    if hasattr(pe,'DIRECTORY_ENTRY_IMPORT'):
        for e in pe.DIRECTORY_ENTRY_IMPORT:
            names=[(i.name or b'#%d'%i.ordinal).decode() for i in e.imports]
            print("  IMPORT",e.dll.decode(),len(names),":", " ".join(names[:400]) if '-v' in sys.argv[0:1] or len(names)<60 else " ".join(names[:60])+" ...")
    if hasattr(pe,'DIRECTORY_ENTRY_EXPORT'):
        ex=[(s.name or b'#').decode() for s in pe.DIRECTORY_ENTRY_EXPORT.symbols]
        print("  EXPORTS",len(ex),":"," ".join(ex[:120]))
