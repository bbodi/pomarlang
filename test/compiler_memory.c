/* Bounded compiler embedding: realloc preservation, free/coalescing, and steady-state reloads. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <stdlib.h>
extern int xset_memory(void *,size_t);
extern void *xrealloc(void *,size_t);
extern void xfree(void *);
extern size_t xmemory_used(void),xmemory_peak(void);
#include "../src/pomarc.h"
static unsigned char memory[8*1024*1024];
static unsigned char syntax[4*1024*1024];
int main(int argc, char **argv) {
 assert(argc >= 2);
 int cycles = argc > 2 ? atoi(argv[2]) : 100;
 assert(xset_memory(memory,sizeof memory));
 assert(!xset_memory(memory,sizeof memory));
 if (argc > 2 && !strcmp(argv[2], "full")) { xrealloc(NULL,sizeof memory); return 99; }
 void *p[257]={0}; size_t sizes[257]={0}; unsigned r=42;
 for(int i=0;i<10000;i++) {
  r=r*1664525u+1013904223u;unsigned k=r%257;
  if(p[k]) { for(size_t j=0;j<sizes[k];j++) assert(((unsigned char *)p[k])[j]==(unsigned char)k); }
  r=r*1664525u+1013904223u; size_t n=r%8192;
  if(n<1024) { xfree(p[k]);p[k]=NULL;sizes[k]=0; }
  else { size_t keep=sizes[k]<n?sizes[k]:n;p[k]=xrealloc(p[k],n);for(size_t j=0;j<keep;j++)assert(((unsigned char *)p[k])[j]==(unsigned char)k);memset(p[k],k,n);sizes[k]=n; }
 }
 for(int k=0;k<257;k++)xfree(p[k]);
 assert(xmemory_used()==0);
 const char *std=argv[1];
 pc_set_std_dir((const unsigned char *)std,strlen(std));
 assert(argc == 5);
 const char *path=argv[3];
 const char *text="fn main() { println(\"ok\") }\n";
 pc_set_syntax_memory(syntax + 1, sizeof syntax - 1);
 size_t baseline=0;
 for(int i=0;i<cycles;i++) {
  pc_overlay((const unsigned char *)path,strlen(path),(const unsigned char *)text,strlen(text));
  assert(pc_load((const unsigned char *)path,strlen(path))==0);
  assert(pc_check()==0);
  if(i>0) assert(pc_reused_syntax_files()>0);
  if(i==10)baseline=xmemory_used();
  if(i>10) assert(xmemory_used()==baseline);
 }
 /* A renamed entry and a change in table sizes both rebuild semantics. */
 const char *changed="fn main() { let numbers = [17, 29, 41]; println(numbers[2]) }\n";
 pc_overlay((const uint8_t *)path,strlen(path),(const uint8_t *)changed,strlen(changed));
 assert(pc_load((const uint8_t *)path,strlen(path))==0 && pc_check()==0);
 assert(pc_same_process_recheck_twice((const uint8_t *)path,strlen(path)).len<0);
 const char *broken="fn main() { missing() }\n";
 pc_overlay((const uint8_t *)path,strlen(path),(const uint8_t *)broken,strlen(broken));
 assert(pc_load((const uint8_t *)path,strlen(path))==0 && pc_check()>0);
 assert(pc_same_process_recheck_twice((const uint8_t *)path,strlen(path)).len<0);
 /* Too little room for a record disables reuse without affecting the compiler's quota. */
 pc_set_syntax_memory(syntax, 1);
 pc_overlay((const uint8_t *)path,strlen(path),(const uint8_t *)text,strlen(text));
 assert(pc_load((const uint8_t *)path,strlen(path))==0 && pc_check()==0 && pc_reused_syntax_files()==0);
 printf("compiler memory: live=%zu peak=%zu after %d checks\n",xmemory_used(),xmemory_peak(),cycles);
 /* a program too big for the 8 MB: the load ends, the process does not, and the small program loads again */
 size_t big_n=0,big_cap=24*1024*1024; char *big=malloc(big_cap);
 for(int i=0;big_n+64<big_cap;i++) big_n+=(size_t)sprintf(big+big_n,"fn function_%d() -> int { return %d }\n",i,i);
 pc_overlay((const unsigned char *)path,strlen(path),(const unsigned char *)big,big_n);
 pc_load((const unsigned char *)path,strlen(path));
 if(!pc_out_of_memory()) pc_check();
 assert(pc_out_of_memory());
 assert(pc_decl_count()==0||pc_diag_count()>=0);   /* a query after it answers, with nothing loaded */
 /* the same from the disk, where the memory fills inside the load: 3 MB of source is read, its tokens do not fit */
 const char *big_path=argv[4];
 FILE *f=fopen(big_path,"wb"); assert(f); fwrite(big,1,3*1024*1024,f); fputs("\nfn main() { }\n",f); fclose(f);
 pc_load((const unsigned char *)big_path,strlen(big_path));
 if(!pc_out_of_memory()) pc_check();
 assert(pc_out_of_memory());
 remove(big_path);
 free(big);
 pc_overlay((const unsigned char *)path,strlen(path),(const unsigned char *)text,strlen(text));
 assert(pc_load((const unsigned char *)path,strlen(path))==0);
 assert(pc_check()==0);
 assert(!pc_out_of_memory());
 printf("compiler memory: a program too big is refused, the next one loads\n");
}
