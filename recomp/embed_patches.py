"""Embed the nfs5.dll patch ranges the code was generated from, so the runtime can check at start
that nfs5.dll (with the current nfs5.ini) still patches the game the same way.
usage: embed_patches.py patches.bin out.c"""
import sys
d = open(sys.argv[1], 'rb').read()
body = ','.join(str(b) for b in d)
open(sys.argv[2], 'w').write(f"const unsigned char NFS5_PATCH_BLOB[{len(d)}] = {{{body}}};\nconst unsigned NFS5_PATCH_BLOB_SIZE = {len(d)};\n")
