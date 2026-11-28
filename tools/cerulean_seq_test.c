#define _CRT_SECURE_NO_WARNINGS
#include "../letsgo-recomp-main/runtime/hle/cerulean_seq.c"

static bool load_file(const char *dir,const char *name,CerSeqFile *out) {
    size_t a=strlen(dir),b=strlen(name),n; char *path; FILE *f; long length; uint8_t *data;
    out->data=NULL; out->size=0;
    if(a>SIZE_MAX-b-7) return false;
    path=(char *)malloc(a+b+7); if(!path) return false;
    snprintf(path,a+b+7,"%s/%s.bseq",dir,name); f=fopen(path,"rb");
    if(!f) fprintf(stderr,"Cannot open %s\n",path);
    free(path); if(!f) return false;
    if(fseek(f,0,SEEK_END) || (length=ftell(f))<0 || fseek(f,0,SEEK_SET)) { fclose(f); return false; }
    n=(size_t)length; data=(uint8_t *)malloc(n?n:1);
    if(!data) { fclose(f); return false; }
    if(fread(data,1,n,f)!=n) { free(data); fclose(f); return false; }
    if(fclose(f)) { free(data); return false; }
    out->data=data; out->size=n; return true;
}
int main(int argc,char **argv) {
    CerSeqFile src[3]={{0}},ref={0}; int i,status=0;
    const char *const sources[]={"ee410","ee420","ee620"};
    if(argc!=3) { fprintf(stderr,"Usage: cerulean_seq_test <romfs sequence dir> <reference dir>\n"); return 1; }
    for(i=0;i<3;++i) if(!load_file(argv[1],sources[i],&src[i])) { status=1; goto cleanup; }
    for(i=0;i<cerulean_seq_count();++i) {
        uint8_t *out=NULL; size_t size=0,j,common; const char *name=cerulean_seq_name(i);
        if(!cerulean_seq_compose(i,src[0],src[1],src[2],&out,&size)) { fprintf(stderr,"Composition failed: %s\n",name); status=1; continue; }
        if(!load_file(argv[2],name,&ref)) { free(out); status=1; continue; }
        common=size<ref.size?size:ref.size;
        for(j=0;j<common && out[j]==ref.data[j];++j) {}
        if(j==common && size==ref.size) printf("OK %s %zu\n",name,size);
        else {
            printf("DIFF %s at offset %zu (got ",name,j);
            if(j<size) printf("%u",(unsigned)out[j]); else printf("EOF");
            printf(", want ");
            if(j<ref.size) printf("%u",(unsigned)ref.data[j]); else printf("EOF");
            printf(")\n"); status=1;
        }
        free(out); free((void *)ref.data); ref.data=NULL;
    }
cleanup:
    for(i=0;i<3;++i) free((void *)src[i].data);
    return status;
}
