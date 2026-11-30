#include "ESP32StorageLibrary.h"
#include "miniz/miniz.h"
#include <esp_heap_caps.h>
#include <vector>
#include <errno.h>

namespace {
static const size_t kMaxEntries = 128;
static const size_t kMaxSources = 16;
static const size_t kMaxPath = 240;
static const uint8_t kMaxDepth = 16;
static const size_t kChunk = 512;

struct Entry {
  String path;
  String name;
  bool directory;
  uint32_t size;
  uint32_t crc;
  uint32_t packed;
  uint32_t offset;
  uint16_t method;
  uint16_t flags;
};
struct Build {
  fs::FS &fs;
  std::vector<Entry> entries;
  ESP32StorageZipProgressCallback callback;
  void *context;
  uint64_t totalBytes = 0;
  uint64_t doneBytes = 0;
  uint32_t totalEntries = 0;
  uint32_t doneEntries = 0;
  bool cancelled = false;
  String error;
  String currentEntry;
  uint64_t plannedStoreBytes = 0;
  Build(fs::FS &f, ESP32StorageZipProgressCallback cb, void *ctx)
      : fs(f), callback(cb), context(ctx) { entries.reserve(kMaxEntries); }
  bool report() {
    // Each call site is at a bounded work unit (directory entry, ZIP record,
    // or at most a 512-byte data chunk); yield so the worker does not starve
    // the idle task while scanning, compressing, or validating.
    delay(0);
    if (!callback) return true;
    if (!callback(context, doneBytes, totalBytes, doneEntries, totalEntries)) {
      cancelled = true;
      return false;
    }
    return true;
  }
};

static void *zipAlloc(void *, size_t n, size_t size) {
  if (size && n > SIZE_MAX / size) return nullptr;
  size_t bytes = n * size;
  void *p = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : heap_caps_malloc(bytes, MALLOC_CAP_8BIT);
}
static void zipFree(void *, void *p) { if (p) heap_caps_free(p); }
static uint16_t r16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1]<<8); }
static uint32_t r32(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1]<<8) | ((uint32_t)p[2]<<16) | ((uint32_t)p[3]<<24); }
static uint32_t crcStep(uint32_t c,const uint8_t *p,size_t n) {
  for(size_t i=0;i<n;i++){ c^=p[i]; for(uint8_t b=0;b<8;b++) c=(c>>1)^(0xedb88320UL & (-(int32_t)(c&1))); }
  return c;
}
static bool readAt(File &f,uint32_t p,uint8_t *b,size_t n) { return f.seek(p) && f.read(b,n)==(int)n; }
static String normPath(String p) {
  p.replace('\\','/'); if(!p.startsWith("/")) p="/"+p;
  while(p.indexOf("//")>=0) p.replace("//","/");
  while(p.length()>1 && p.endsWith("/")) p.remove(p.length()-1);
  return p;
}
static bool pathUnder(const String &child,const String &parent) {
  String c=child, p=parent; c.toLowerCase(); p.toLowerCase();
  return c==p || (c.startsWith(p) && c.length()>p.length() && c[p.length()]=='/');
}
static bool safeFsPath(const String &p) {
  if(p.length()<2 || p[0]!='/' || p.indexOf('\\')>=0 || p.indexOf(':')>=0) return false;
  int start=1;
  while(start<p.length()) {
    int slash=p.indexOf('/',start), end=slash<0?p.length():slash;
    String part=p.substring(start,end);
    if(!part.length() || part=="." || part=="..") return false;
    if(slash<0) break; start=slash+1;
  }
  return true;
}
static String lower(String s) { s.toLowerCase(); return s; }
static bool reservedPath(const String &p) {
  static const char *reserved[]={"/StorageLibraryBackup","/StorageLibraryQueue","/.pc-tmp"};
  for(const char *r:reserved) if(pathUnder(p,String(r))) return true;
  return false;
}
static bool safeEntry(const String &s) {
  if(!s.length() || s.length()>255 || s.startsWith("/") || s.indexOf('\\')>=0 || s.indexOf(':')>=0) return false;
  int start=0;
  while(start<s.length()) {
    int slash=s.indexOf('/',start), end=slash<0?s.length():slash;
    String part=s.substring(start,end);
    if(!part.length() || part=="." || part=="..") return false;
    for(size_t i=0;i<part.length();i++) if((uint8_t)part[i]<32) return false;
    if(slash<0) break; start=slash+1;
  }
  return true;
}
static bool nameAvailable(const Build &b,const String &name,bool dir) {
  String key=lower(name);
  if(key.endsWith("/")) key.remove(key.length()-1);
  for(const Entry &e:b.entries) {
    String old=lower(e.name);
    if(old.endsWith("/")) old.remove(old.length()-1);
    if(old==key) return false;
    // A path cannot be both a file and an ancestor directory.
    if(key.startsWith(old+"/") && !e.directory) return false;
    if(old.startsWith(key+"/") && !dir) return false;
  }
  return true;
}
static bool addEntry(Build &b,const String &path,const String &name,bool dir) {
  if(b.entries.size()>=kMaxEntries || path.length()>kMaxPath || !safeEntry(name) || !nameAvailable(b,name,dir)) return false;
  if(!dir && reservedPath(path)) return true; // reserved descendants are never included
  Entry e; e.path=path; e.name=name; if(dir && !e.name.endsWith("/")) e.name+="/";
  e.directory=dir; e.size=e.crc=e.packed=e.offset=0; e.method=0; e.flags=0;
  b.entries.push_back(e); ++b.totalEntries;
  return true;
}
static bool scanNode(Build &b,const String &path,const String &name,uint8_t depth) {
  if(!b.report()) return false;
  if(path.length()>kMaxPath || !safeEntry(name)) return false;
  if(reservedPath(path)) return true;
  File f=b.fs.open(path,FILE_READ);
  if(!f) return false;
  bool isDir=f.isDirectory();
  if(!isDir) {
    uint64_t size=f.size(); f.close();
    if(size>0xffffffffUL || !addEntry(b,path,name,false) || b.totalBytes+size>0xffffffffUL) return false;
    b.entries.back().size=(uint32_t)size; b.totalBytes+=size; return true;
  }
  f.close();
  if(depth>=kMaxDepth || !addEntry(b,path,name,true)) return false;
  File dir=b.fs.open(path,FILE_READ); if(!dir || !dir.isDirectory()){if(dir)dir.close();return false;}
  size_t childCount=0;
  while(true) {
    if(!b.report()){dir.close();return false;}
    File child=dir.openNextFile(); if(!child) break;
    String full=normPath(String(child.path()));
    String nm=String(child.name()); int slash=nm.lastIndexOf('/'); if(slash>=0) nm=nm.substring(slash+1);
    child.close();
    if(!nm.length() || nm=="." || nm=="..") { dir.close(); return false; }
    if(reservedPath(full)) continue;
    if(++childCount>32 || full.length()>kMaxPath) { dir.close(); return false; }
  }
  dir.close();
  // Reopen for each child so recursion holds no large child-name array or
  // parent directory handle. This trades a bounded rescan for low stack/RAM.
  for(size_t wanted=0;wanted<childCount;wanted++) {
    if(!b.report()) return false;
    File parent=b.fs.open(path,FILE_READ); if(!parent||!parent.isDirectory()){if(parent)parent.close();return false;}
    size_t seen=0; String childPath, childName; bool gotWanted=false;
    while(true) {
      File child=parent.openNextFile(); if(!child) break;
      String full=normPath(String(child.path()));
      String nm=String(child.name()); int slash=nm.lastIndexOf('/'); if(slash>=0) nm=nm.substring(slash+1);
      child.close();
      if(reservedPath(full)) continue;
      if(seen++==wanted) { childPath=full; childName=name+"/"+nm; gotWanted=true; break; }
    }
    parent.close();
    if(!gotWanted || !scanNode(b,childPath,childName,depth+1)) return false;
  }
  return true;
}
static bool verifyArchive(Build &b,const String &path) {
  File z=b.fs.open(path,FILE_READ); if(!z || z.isDirectory()){if(z)z.close();return false;}
  uint64_t len64=z.size(); if(len64<22 || len64>0xffffffffUL){z.close();return false;}
  uint32_t len=(uint32_t)len64, start=len>65557?len-65557:0, eocd=0; bool found=false;
  for(uint32_t p=len-22;;--p) {
    if(!b.report()){z.close();return false;}
    uint8_t e[22]; if(!readAt(z,p,e,22)) break;
    if(r32(e)==0x06054b50UL && (uint64_t)p+22+r16(e+20)<=len){eocd=p;found=true;break;}
    if(p==start)break;
  }
  uint8_t end[22];
  if(!found || !readAt(z,eocd,end,22)){z.close();return false;}
  uint16_t count=r16(end+10); uint32_t csize=r32(end+12), coff=r32(end+16);
  if(r16(end+4)||r16(end+6)||r16(end+8)!=count||count!=b.entries.size()||(uint64_t)coff+csize>eocd){z.close();return false;}
  uint32_t pos=coff, cend=coff+csize; uint8_t in[512], out[512];
  for(uint16_t i=0;i<count;i++) {
    if(!b.report()){z.close();return false;}
    uint8_t h[46]; if(pos>cend||cend-pos<46||!readAt(z,pos,h,46)||r32(h)!=0x02014b50UL){z.close();return false;}
    uint16_t flags=r16(h+8),method=r16(h+10),nn=r16(h+28),xn=r16(h+30),cn=r16(h+32);
    uint32_t crc=r32(h+16),packed=r32(h+20),usize=r32(h+24),off=r32(h+42);
    if(flags&1 || (method!=0&&method!=8) || !nn || nn>255 || (uint64_t)pos+46+nn+xn+cn>cend){z.close();return false;}
    char name[256]; if(!readAt(z,pos+46,(uint8_t*)name,nn)){z.close();return false;} name[nn]=0;
    const Entry &expected=b.entries[i];
    if(String(name)!=expected.name || flags!=expected.flags || method!=expected.method || crc!=expected.crc || usize!=expected.size || packed!=expected.packed){z.close();return false;}
    uint64_t next=(uint64_t)pos+46+nn+xn+cn; pos=(uint32_t)next;
    uint8_t lh[30]; if(off>coff||coff-off<30||!readAt(z,off,lh,30)||r32(lh)!=0x04034b50UL||r16(lh+6)!=flags||r16(lh+8)!=method){z.close();return false;}
    if(flags&0x0008) {
      if(r32(lh+14)||r32(lh+18)||r32(lh+22)){z.close();return false;}
    } else if(r32(lh+14)!=crc||r32(lh+18)!=packed||r32(lh+22)!=usize){z.close();return false;}
    uint64_t data64=(uint64_t)off+30+r16(lh+26)+r16(lh+28);
    uint32_t descriptorLength=(flags&0x0008)?16:0;
    if(data64>coff || (uint64_t)packed+descriptorLength>coff-data64){z.close();return false;}
    if(expected.directory) { if(usize||packed||crc){z.close();return false;} ++b.doneEntries; continue; }
    if(!z.seek((uint32_t)data64)){z.close();return false;}
    uint32_t remaining=packed, produced=0, crcNow=0xffffffffUL; bool ok=true;
    if(method==0) {
      while(remaining) {
        if(!b.report()){z.close();return false;}
        size_t want=remaining<sizeof(out)?remaining:sizeof(out); int got=z.read(out,want);
        if(got<=0){ok=false;break;}
        crcNow=crcStep(crcNow,out,got); remaining-=got; produced+=got; b.doneBytes+=got;
      }
    } else {
      mz_stream s={}; s.zalloc=zipAlloc; s.zfree=zipFree;
      bool ready=mz_inflateInit2(&s,-MZ_DEFAULT_WINDOW_BITS)==MZ_OK; if(!ready)ok=false;
      int status=MZ_OK;
      while(ok && status!=MZ_STREAM_END) {
        if(!b.report()){if(ready)mz_inflateEnd(&s);z.close();return false;}
        if(!s.avail_in && remaining) {
          size_t want=remaining<sizeof(in)?remaining:sizeof(in); int got=z.read(in,want);
          if(got<=0){ok=false;break;} remaining-=got; s.next_in=in; s.avail_in=got;
        }
        s.next_out=out; s.avail_out=sizeof(out); status=mz_inflate(&s,MZ_NO_FLUSH);
        size_t made=sizeof(out)-s.avail_out;
        if(made){crcNow=crcStep(crcNow,out,made);produced+=(uint32_t)made;b.doneBytes+=made;}
        if(status!=MZ_OK&&status!=MZ_STREAM_END)ok=false;
        if(status==MZ_OK&&!made&&!s.avail_in&&!remaining)ok=false;
      }
      if(s.total_in!=packed)ok=false;
      if(ready)mz_inflateEnd(&s);
    }
    crcNow^=0xffffffffUL;
    if(!ok||remaining||produced!=usize||crcNow!=crc){z.close();return false;}
    if(flags&0x0008) {
      if(!b.report()){z.close();return false;}
      uint8_t descriptor[16];
      if(!readAt(z,(uint32_t)(data64+packed),descriptor,sizeof(descriptor))||
         r32(descriptor)!=0x08074b50UL||r32(descriptor+4)!=crc||
         r32(descriptor+8)!=packed||r32(descriptor+12)!=usize){z.close();return false;}
    }
    ++b.doneEntries; delay(1);
  }
  z.close(); return pos==cend;
}
static bool writeExact(Build &b,File &f,const void *data,size_t size,const char *what) {
  const uint8_t *bytes=(const uint8_t*)data;
  if(!size) return true;
  if(!f) {
    b.error=String("Filesystem write failed in ")+what+" for "+b.currentEntry+" (invalid output handle).";
    return false;
  }
  size_t start=f.position();
  size_t written=0;
  // A positive partial write advances the source pointer by exactly the
  // accepted count. A zero write is terminal; never resend the same bytes.
  while(written<size) {
    uint64_t offset64=(uint64_t)start+written;
    if(offset64+size-written>0xffffffffULL) {
      b.error=String("ZIP32 size limit reached in ")+what+" for "+b.currentEntry+" at offset "+String((unsigned long)offset64)+".";
      return false;
    }
    size_t expectedPosition=(size_t)offset64;
    size_t positionBefore=f.position();
    if(positionBefore!=expectedPosition) {
      b.error=String("Filesystem output position mismatch in ")+what+" for "+b.currentEntry+
        " (expected "+String((unsigned long)expectedPosition)+", current "+String((unsigned long)positionBefore)+
        ", wanted "+String((unsigned long)size)+", accepted "+String((unsigned long)written)+").";
      return false;
    }
    errno=0;
    size_t accepted=f.write(bytes+written,size-written);
    int writeErrno=errno;
    int writeError=f.getWriteError();
    size_t positionAfter=f.position();
    if(accepted>size-written || accepted==0 ||
       (uint64_t)positionAfter!=(uint64_t)positionBefore+accepted ||
       writeErrno!=0 || writeError!=0) {
      size_t acceptedTotal=written+(accepted<=size-written?accepted:0);
      b.error=String("Filesystem write failed in ")+what+" for "+b.currentEntry+
        " (offset "+String((unsigned long)start)+", wanted "+String((unsigned long)size)+
        " bytes, accepted "+String((unsigned long)acceptedTotal)+", errno "+String(writeErrno)+
        ", writeError "+String(writeError)+", position "+String((unsigned long)positionAfter)+").";
      return false;
    }
    written+=accepted;
  }
  return true;
}
static bool emit16(Build &b,File &f,uint16_t v,const char *what) {
  uint8_t bytes[2]={(uint8_t)v,(uint8_t)(v>>8)}; return writeExact(b,f,bytes,sizeof(bytes),what);
}
static bool emit32(Build &b,File &f,uint32_t v,const char *what) {
  return emit16(b,f,(uint16_t)v,what) && emit16(b,f,(uint16_t)(v>>16),what);
}
static bool writeZip(Build &b,File &zip,bool compress,int level) {
  uint8_t input[512], output[512];
  for(Entry &e:b.entries) {
    if(!b.report()) { b.error="ZIP cancelled during write."; return false; }
    b.currentEntry=e.name;
    e.offset=(uint32_t)zip.position(); e.method=(!e.directory&&compress)?8:0; e.flags=e.directory?0:0x0008;
    uint16_t nl=(uint16_t)e.name.length();
    if(!emit32(b,zip,0x04034b50,"local header")||!emit16(b,zip,20,"local header")||
       !emit16(b,zip,e.flags,"local header")||!emit16(b,zip,e.method,"local header")||
       !emit16(b,zip,0,"local header")||!emit16(b,zip,33,"local header")||
       !emit32(b,zip,0,"local header")||!emit32(b,zip,0,"local header")||
       !emit32(b,zip,0,"local header")||!emit16(b,zip,nl,"local header")||
       !emit16(b,zip,0,"local header")||!writeExact(b,zip,e.name.c_str(),nl,"local filename")) return false;
    if(e.directory){e.crc=e.packed=0;++b.doneEntries;continue;}
    File src=b.fs.open(e.path,FILE_READ);
    if(!src||src.isDirectory()){if(src)src.close();b.error="Could not reopen source file: "+e.path;return false;}
    size_t initialSize=src.size();
    if((uint64_t)initialSize!=e.size){src.close();b.error="Source file size changed after scanning: "+e.path+" (scanned "+String((unsigned long)e.size)+", current "+String((unsigned long)initialSize)+" bytes).";return false;}
    if(!src.seek(0)){src.close();b.error="Could not seek to the start of source file: "+e.path;return false;}
    uint32_t crc=0xffffffffUL,copied=0; mz_stream s={};bool ready=false,ok=true;
    if(e.method==8) {
      s.zalloc=zipAlloc;s.zfree=zipFree;
      int status=mz_deflateInit2(&s,level,MZ_DEFLATED,-MZ_DEFAULT_WINDOW_BITS,8,MZ_DEFAULT_STRATEGY);
      if(status!=MZ_OK){
        src.close();
        b.error=status==MZ_MEM_ERROR
          ? String("Not enough heap for DEFLATE state (free heap: ")+ESP.getFreeHeap()+" bytes)."
          : String("Could not initialize DEFLATE (status ")+status+", free heap: "+ESP.getFreeHeap()+" bytes).";
        return false;
      }
      ready=true;
    }
    while(copied<e.size) {
      if(!b.report()){ok=false;b.error="ZIP cancelled during file data.";break;}
      size_t offsetBefore=src.position();
      if(offsetBefore!=(size_t)copied){ok=false;b.error=String("Source read offset changed unexpectedly: ")+e.path+" (expected "+String((unsigned long)copied)+", current "+String((unsigned long)offsetBefore)+").";break;}
      size_t want=e.size-copied<sizeof(input)?e.size-copied:sizeof(input);
      size_t got=0; int readErrno=0, availableAtRead=0; size_t sizeAtRead=src.size();
      for(uint8_t attempt=0;attempt<3;attempt++) {
        if(attempt>0) {
          // A zero-byte fread can leave the C stream's EOF/error state latched.
          // Reopen at the exact offset so a transient filesystem read failure
          // gets a fresh handle, while preserving the original source bytes.
          src.close(); delay(2); errno=0;
          src=b.fs.open(e.path,FILE_READ); readErrno=errno;
          if(!src || src.isDirectory()){got=(size_t)-1;sizeAtRead=0;availableAtRead=0;break;}
          sizeAtRead=src.size(); availableAtRead=src.available();
          if((uint64_t)sizeAtRead!=e.size){ok=false;b.error=String("Source file size changed during read retry: ")+e.path+" (expected "+String((unsigned long)e.size)+", current "+String((unsigned long)sizeAtRead)+" bytes).";break;}
          if(!src.seek((uint32_t)offsetBefore)){ok=false;b.error=String("Could not resume source read: ")+e.path+" at offset "+String((unsigned long)offsetBefore)+".";break;}
        }
        errno=0;
        got=src.read(input,want);
        readErrno=errno;
        if(got!=0 && got!=(size_t)-1) break;
        sizeAtRead=src.size(); availableAtRead=src.available();
        if((got==0 && sizeAtRead<=offsetBefore) || attempt==2) break;
      }
      if(!ok) break;
      size_t offsetAfter=src.position();
      if(got==0 || got==(size_t)-1 || got>want) {
        ok=false;
        b.error=String("Could not read source file data: ")+e.path+
          " (offset "+String((unsigned long)offsetBefore)+"/"+String((unsigned long)e.size)+
          ", current size "+String((unsigned long)sizeAtRead)+" bytes, available "+
          String(availableAtRead)+", read "+String((unsigned long)got)+
          ", errno "+String(readErrno)+").";
        break;
      }
      if(offsetAfter!=offsetBefore+got) {
        ok=false;
        b.error=String("Source read position changed unexpectedly: ")+e.path+
          " (before "+String((unsigned long)offsetBefore)+", read "+
          String((unsigned long)got)+", after "+String((unsigned long)offsetAfter)+").";
        break;
      }
      copied+=(uint32_t)got;crc=crcStep(crc,input,got);
      if(e.method==0){if(!writeExact(b,zip,input,(size_t)got,"stored file data")){ok=false;break;}}
      else {
        s.next_in=input;s.avail_in=(unsigned int)got;
        while(s.avail_in) {
          unsigned int before=s.avail_in;
          s.next_out=output;s.avail_out=sizeof(output);int st=mz_deflate(&s,MZ_NO_FLUSH);
          size_t made=sizeof(output)-s.avail_out;
          if(st!=MZ_OK){ok=false;b.error=String("DEFLATE failed (status ")+st+") for "+e.path;break;}
          if(made&&!writeExact(b,zip,output,made,"compressed file data")){ok=false;break;}
          if(before==s.avail_in&&!made) {
            if(!b.report()&&b.cancelled) b.error="ZIP cancelled during DEFLATE.";
            else b.error="DEFLATE made no progress for "+e.path;
            ok=false;break;
          }
        }
      }
      if(!ok)break;b.doneBytes+=(uint32_t)got;delay(1);
    }
    if(e.method==8&&ok) {
      int st=MZ_OK;
      do {
        if(!b.report()){ok=false;b.error="ZIP cancelled while finishing DEFLATE.";break;}
        s.next_in=nullptr;s.avail_in=0;s.next_out=output;s.avail_out=sizeof(output);st=mz_deflate(&s,MZ_FINISH);
        size_t made=sizeof(output)-s.avail_out;
        if(made&&!writeExact(b,zip,output,made,"final DEFLATE data")){ok=false;break;}
        if(st!=MZ_OK&&st!=MZ_STREAM_END){ok=false;b.error=String("DEFLATE finalization failed (status ")+st+") for "+e.path;break;}
        if(st==MZ_OK&&!made){ok=false;b.error="DEFLATE finalization made no progress for "+e.path;break;}
      } while(st==MZ_OK);
    }
    size_t finalSourceSize=src.size();
    if(ok && (uint64_t)finalSourceSize!=e.size){ok=false;b.error=String("Source file size changed while reading: ")+e.path+" (expected "+String((unsigned long)e.size)+", current "+String((unsigned long)finalSourceSize)+" bytes).";}
    src.close();
    uint64_t streamOut64=s.total_out;
    uint32_t streamOut=(uint32_t)streamOut64;
    if(ready)mz_deflateEnd(&s);
    if(!ok)return false;
    if(copied!=e.size){b.error="Source ended before its scanned size: "+e.path;return false;}
    if(e.method==8 && streamOut64>0xffffffffUL){b.error="Compressed file exceeds ZIP32 size limit: "+e.path;return false;}
    e.crc=crc^0xffffffffUL;e.packed=e.method==8?streamOut:e.size;
    if(e.flags&0x0008) {
      if(!emit32(b,zip,0x08074b50,"data descriptor")||!emit32(b,zip,e.crc,"data descriptor")||
         !emit32(b,zip,e.packed,"data descriptor")||!emit32(b,zip,e.size,"data descriptor")) return false;
    }
    ++b.doneEntries;
  }
  uint32_t central=(uint32_t)zip.position();
  for(const Entry &e:b.entries) {
    b.currentEntry=e.name;
    if(!b.report()){b.error="ZIP cancelled while writing central directory.";return false;}
    uint16_t nl=(uint16_t)e.name.length();
    if(!emit32(b,zip,0x02014b50,"central directory")||!emit16(b,zip,20,"central directory")||
       !emit16(b,zip,20,"central directory")||!emit16(b,zip,e.flags,"central directory")||
       !emit16(b,zip,e.method,"central directory")||!emit16(b,zip,0,"central directory")||
       !emit16(b,zip,33,"central directory")||!emit32(b,zip,e.crc,"central directory")||
       !emit32(b,zip,e.packed,"central directory")||!emit32(b,zip,e.size,"central directory")||
       !emit16(b,zip,nl,"central directory")||!emit16(b,zip,0,"central directory")||
       !emit16(b,zip,0,"central directory")||!emit16(b,zip,0,"central directory")||
       !emit16(b,zip,0,"central directory")||!emit32(b,zip,0,"central directory")||
       !emit32(b,zip,e.offset,"central directory")||!writeExact(b,zip,e.name.c_str(),nl,"central filename")) return false;
  }
  uint32_t end=(uint32_t)zip.position();
  if(end<central||b.entries.size()>65535){b.error="ZIP32 central-directory limit exceeded.";return false;}
  if(!emit32(b,zip,0x06054b50,"end record")||!emit16(b,zip,0,"end record")||!emit16(b,zip,0,"end record")||
     !emit16(b,zip,(uint16_t)b.entries.size(),"end record")||!emit16(b,zip,(uint16_t)b.entries.size(),"end record")||
     !emit32(b,zip,end-central,"end record")||!emit32(b,zip,central,"end record")||!emit16(b,zip,0,"end record")) return false;
  zip.flush();
  if(zip.getWriteError()!=0){b.error="Filesystem reported an error flushing the ZIP staging file.";return false;}
  return true;
}
static bool pickStage(fs::FS &fs,const String &dest,String &stage) {
  uint32_t seed=esp_random();
  for(uint8_t i=0;i<16;i++) {
    stage=dest+".zipstage-"+String(seed+i,HEX);
    if(!fs.exists(stage))return true;
  }
  return false;
}
}

bool ESP32StorageLibrary::createZip(const ESP32StorageZipSource *sources,size_t sourceCount,
                                    const String &destinationZip,bool compress,int compressionLevel,
                                    ESP32StorageZipProgressCallback progress,void *context) {
  if(!sources||!sourceCount||sourceCount>kMaxSources)return setError("ZIP needs 1 to 16 selected files or folders.");
  if(compress&&(compressionLevel<1||compressionLevel>9))return setError("Compression level must be from 1 to 9.");
  String dest=normPath(destinationZip); if(!safeFsPath(dest)||dest.length()>kMaxPath)return setError("Invalid ZIP destination path.");
  if(_fs.exists(dest))return setError("ZIP destination already exists: "+dest);
  String destParent=dest.substring(0,dest.lastIndexOf('/'));if(!destParent.length())destParent="/";
  if(!_fs.exists(destParent)||!_fs.open(destParent,FILE_READ).isDirectory())return setError("ZIP destination folder does not exist.");
  Build b(_fs,progress,context); std::vector<String> selected; selected.reserve(sourceCount);
  for(size_t i=0;i<sourceCount;i++) {
    String p=normPath(String(sources[i].sourcePath?sources[i].sourcePath:""));
    String n=String(sources[i].entryName?sources[i].entryName:" ");
    if(n==" ") n=p.substring(p.lastIndexOf('/')+1);
    if(!safeFsPath(p)||!safeEntry(n)||reservedPath(p))return setError("Unsafe, reserved, or empty source selection.");
    if(pathUnder(dest,p))return setError("ZIP destination cannot be inside a selected source folder.");
    File src=_fs.open(p,FILE_READ);if(!src)return setError("Could not open selected source: "+p);src.close();
    for(const String &old:selected) if(pathUnder(p,old)||pathUnder(old,p))return setError("Selected paths overlap: "+p);
    selected.push_back(p);
    if(!scanNode(b,p,n,0))return setError(b.cancelled?"ZIP creation cancelled during source scan.":"Invalid source tree, duplicate ZIP name, or ZIP limits exceeded: "+p);
  }
  if(b.entries.empty())return setError("No files or directories were selected for ZIP.");
  if(!compress) {
    uint64_t exactBytes=22; // EOCD
    for(const Entry &entry:b.entries) {
      uint64_t nameLength=entry.name.length();
      exactBytes+=30+nameLength+46+nameLength+(entry.directory?0:(uint64_t)entry.size+16);
      if(exactBytes>0xffffffffULL)return setError("Store ZIP exceeds the ZIP32 4 GiB size limit.");
    }
    b.plannedStoreBytes=exactBytes;
  }
  b.doneBytes=0;b.doneEntries=0;b.totalBytes*=2;b.totalEntries*=2;
  if(!b.report())return setError("ZIP creation cancelled before writing.");
  String stage;
  if(!pickStage(_fs,dest,stage))return setError("Could not reserve a unique temporary ZIP path.");
  File z=_fs.open(stage,FILE_WRITE);if(!z)return setError("Could not create temporary ZIP file.");
  bool ok=writeZip(b,z,compress,compressionLevel);z.flush();bool writeErr=z.getWriteError()!=0;z.close();
  if(!ok||writeErr) {
    _fs.remove(stage);
    if(b.cancelled)return setError("ZIP creation cancelled during writing.");
    if(writeErr && !b.error.length()) b.error="Filesystem write error while creating ZIP.";
    if(b.plannedStoreBytes && b.error.length()) b.error+=" Planned Store ZIP size: "+String((unsigned long)b.plannedStoreBytes)+" bytes.";
    return setError(b.error.length()?b.error:"ZIP writer stopped without reporting a cause.");
  }
  if(b.plannedStoreBytes) {
    File check=_fs.open(stage,FILE_READ);
    if(!check || (uint64_t)check.size()!=b.plannedStoreBytes) {
      uint64_t actual=check?check.size():0; if(check)check.close(); _fs.remove(stage);
      return setError(String("Stored ZIP size mismatch (expected ")+String((unsigned long)b.plannedStoreBytes)+", got "+String((unsigned long)actual)+" bytes).");
    }
    check.close();
  }
  // Reset entry counter; the write pass is complete and CRC validation starts.
  if(b.entries.size()<=UINT32_MAX/2) b.doneEntries=(uint32_t)b.entries.size();
  if(!b.report()) { _fs.remove(stage);return setError("ZIP creation cancelled before CRC validation."); }
  if(!verifyArchive(b,stage)) { _fs.remove(stage);return setError(b.cancelled?"ZIP creation cancelled during CRC validation.":"ZIP validation or CRC check failed."); }
  if(!b.report()) { _fs.remove(stage);return setError("ZIP creation cancelled before commit."); }
  if(_fs.exists(dest)) { _fs.remove(stage);return setError("ZIP destination appeared during creation; it was not replaced."); }
  if(!_fs.rename(stage,dest)) { _fs.remove(stage);return setError("Could not commit ZIP archive."); }
  _lastError="";return true;
}
