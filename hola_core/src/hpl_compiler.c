/*
 * hpl_compiler.c — Hola Prompt Language (HPL) compiler implementation.
 * Copyright (C) 2026 Siraj Razick <siraj@cloudgpu.io>
 * GPL-3.0-or-later.
 */
#include "hola/hpl_compiler.h"
#include "hola/token_estimator.h"
#include "hola/prompt_builder.h"
#include "hola/tool.h"
#include "hola/json_utils.h"
#include "hola/strbuf.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>

/* === SHA-256 === */
typedef struct { uint32_t s[8]; uint64_t bits; uint8_t buf[64]; size_t blen; } sha256_t;
#define ROTR(x,n) (((x)>>(n))|((x)<<(32-(n))))
#define CH(x,y,z) (((x)&(y))^((~(x))&(z)))
#define MAJ(x,y,z) (((x)&(y))^((x)&(z))^((y)&(z)))
#define EP0(x) (ROTR(x,2)^ROTR(x,13)^ROTR(x,22))
#define EP1(x) (ROTR(x,6)^ROTR(x,11)^ROTR(x,25))
#define SG0(x) (ROTR(x,7)^ROTR(x,18)^((x)>>3))
#define SG1(x) (ROTR(x,17)^ROTR(x,19)^((x)>>10))
static const uint32_t SK[64] = {
    0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,
    0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
    0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,
    0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
    0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,
    0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
    0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,
    0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
    0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,
    0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
    0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2
};
static void sha256_blk(sha256_t *c, const uint8_t *d) {
    uint32_t a,b,cc,dd,e,f,g,h,t1,t2,m[64];
    for (int i=0,j=0;i<16;++i,j+=4)
        m[i]=((uint32_t)d[j]<<24)|((uint32_t)d[j+1]<<16)|((uint32_t)d[j+2]<<8)|d[j+3];
    for (int i=16;i<64;++i) m[i]=SG1(m[i-2])+m[i-7]+SG0(m[i-15])+m[i-16];
    a=c->s[0];b=c->s[1];cc=c->s[2];dd=c->s[3];e=c->s[4];f=c->s[5];g=c->s[6];h=c->s[7];
    for (int i=0;i<64;++i) {
        t1=h+EP1(e)+CH(e,f,g)+SK[i]+m[i]; t2=EP0(a)+MAJ(a,b,cc);
        h=g;g=f;f=e;e=dd+t1;dd=cc;cc=b;b=a;a=t1+t2;
    }
    c->s[0]+=a;c->s[1]+=b;c->s[2]+=cc;c->s[3]+=dd;
    c->s[4]+=e;c->s[5]+=f;c->s[6]+=g;c->s[7]+=h;
}
static void sha256_init(sha256_t *c) {
    c->blen=0;c->bits=0;
    c->s[0]=0x6a09e667;c->s[1]=0xbb67ae85;c->s[2]=0x3c6ef372;c->s[3]=0xa54ff53a;
    c->s[4]=0x510e527f;c->s[5]=0x9b05688c;c->s[6]=0x1f83d9ab;c->s[7]=0x5be0cd19;
}
static void sha256_upd(sha256_t *c, const uint8_t *d, size_t n) {
    for (size_t i=0;i<n;++i) { c->buf[c->blen++]=d[i]; if (c->blen==64) { sha256_blk(c,c->buf); c->bits+=512; c->blen=0; } }
}
static void sha256_fin(sha256_t *c, uint8_t *o) {
    uint32_t i=c->blen; c->buf[i++]=0x80;
    if (c->blen<56) { while(i<56) c->buf[i++]=0; }
    else { while(i<64) c->buf[i++]=0; sha256_blk(c,c->buf); memset(c->buf,0,56); }
    c->bits+=(uint64_t)c->blen*8;
    for (int j=0;j<8;++j) c->buf[63-j]=(uint8_t)(c->bits>>(j*8));
    sha256_blk(c,c->buf);
    for (i=0;i<4;++i) {
        o[i]=   (c->s[0]>>(24-i*8))&0xff; o[i+4]= (c->s[1]>>(24-i*8))&0xff;
        o[i+8]= (c->s[2]>>(24-i*8))&0xff; o[i+12]=(c->s[3]>>(24-i*8))&0xff;
        o[i+16]=(c->s[4]>>(24-i*8))&0xff; o[i+20]=(c->s[5]>>(24-i*8))&0xff;
        o[i+24]=(c->s[6]>>(24-i*8))&0xff; o[i+28]=(c->s[7]>>(24-i*8))&0xff;
    }
}
void hola_hpl_sha256_hex(const char *text, char *out) {
    sha256_t ctx; uint8_t h[32];
    sha256_init(&ctx); sha256_upd(&ctx,(const uint8_t*)text,strlen(text)); sha256_fin(&ctx,h);
    for (int i=0;i<32;i++) sprintf(out+i*2,"%02x",h[i]);
    out[64]='\0';
}
unsigned hola_hpl_estimate_tokens(const char *text) { return hola_estimate_tokens(text); }

/* === Constants === */
static const char SM[] = "\xC2\xA7";
#define CTX_MAX_CHARS 20000

/* === Section builders === */
static char *build_header(const hola_prompt_input_t *in, const char *h0, const char *h1) {
    hola_sb_t s; hola_sb_init(&s);
    hola_sb_addf(&s,"%sheader: v=%s\n", SM, HOLA_HPL_VERSION);
    hola_sb_addf(&s,"compiler = %s\n", HOLA_HPL_COMPILER_NAME);
    hola_sb_addf(&s,"model = %s\n", in->model?in->model:"unknown");
    hola_sb_addf(&s,"provider = %s\n", in->provider_name?in->provider_name:"openai-compatible");
    if (in->max_tokens>0) hola_sb_addf(&s,"budget = %u\n", in->max_tokens);
    /* tier0_hash/tier1_hash are computed and exposed on the compiled-tiers
     * struct (T->tier0_hash/tier1_hash) for callers/tests that want them,
     * but must never be printed into the header itself: the header is the
     * first thing emitted into tier0, i.e. the first bytes of the whole
     * prompt, and tier1_hash reflects the knowledge graph/context/files
     * tier - content that changes as the project changes. Printing it here
     * rewrote byte 0 of the entire system prompt on nearly every session,
     * defeating provider-side prefix caching for the whole request. */
    (void)h0; (void)h1;
    if (in->config) {
        const char *pn[]={"openai","xml","json","hermes","qwen"};
        int pi=(int)in->config->tool_call_parser;
        if (pi>=0&&pi<5) hola_sb_addf(&s,"tool_parser = %s\n", pn[pi]);
        if (in->config->disable_thinking) hola_sb_add(&s,"thinking = off\n");
    }
    return hola_sb_take(&s);
}

static void add_user_md(hola_sb_t *s) {
    char *user_md=hola_prompt_load_user_md();
    if (user_md && user_md[0]) { hola_sb_add(s,"\n\n## About the user\n\n"); hola_sb_add(s,user_md); }
    free(user_md);
}

static char *build_identity(const hola_prompt_input_t *in) {
    hola_sb_t s; hola_sb_init(&s);
    hola_sb_addf(&s,"%sidentity\n", SM);
    if (in->config && in->config->custom_persona && in->config->system_prompt) {
        hola_sb_add(&s, in->config->system_prompt);   /* the caller's persona replaces SOUL.md */
        add_user_md(&s);
        return hola_sb_take(&s);
    }
    char *soul = NULL;
    if (in->config && in->config->soul_md_path) {
        FILE *f=fopen(in->config->soul_md_path,"r");
        if (f) { fseek(f,0,SEEK_END); long sz=ftell(f); fseek(f,0,SEEK_SET);
            soul=malloc((size_t)sz+1); if (soul) { size_t rd=fread(soul,1,(size_t)sz,f); soul[rd]=0; } fclose(f); }
    }
    if (!soul) soul=hola_prompt_load_soul_md();
    if (soul && soul[0]) {
        char *sc=hola_prompt_scan_content(soul,"SOUL.md");
        if (sc) { hola_sb_add(&s,sc); free(sc); } else hola_sb_add(&s,soul);
        free(soul);
    } else if (in->config && in->config->system_prompt) {
        hola_sb_add(&s, in->config->system_prompt);
    } else {
        hola_sb_add(&s,"You are Hola Agent, an intelligent AI assistant.\nYou are helpful, knowledgeable, and direct.\n");
    }
    add_user_md(&s);
    return hola_sb_take(&s);
}

static char *build_env(void) {
    hola_sb_t s; hola_sb_init(&s);
    hola_sb_addf(&s,"%senv\n", SM);
    char *h=hola_prompt_build_environment_hints();
    if (h) { hola_sb_add(&s,h); free(h); }
    return hola_sb_take(&s);
}

static void make_abbrev(const char *full, char *out, size_t sz) {
    size_t len=strlen(full);
    if (!len) { snprintf(out,sz,"XX"); return; }
    char a=(char)toupper((unsigned char)full[0]), b=0;
    for (size_t i=1;i<len&&!b;i++) { char c=full[i]; if (c=='_'||c=='-') continue; b=(char)toupper((unsigned char)c); }
    if (!b) b='X';
    snprintf(out,sz,"%c%c",a,b);
}

static char *build_dict(const hola_tool_registry_t *reg) {
    hola_sb_t s; hola_sb_init(&s);
    hola_sb_addf(&s,"%sdict\n", SM);
    if (!reg) return hola_sb_take(&s);
    size_t cnt=0;
    hola_tool_entry_t **snap=hola_tool_registry_snapshot((hola_tool_registry_t*)reg,&cnt);
    for (size_t i=0;i<cnt&&i<64;i++) {
        hola_tool_entry_t *e=snap[i]; if (!e||!e->name) continue;
        char ab[4]; make_abbrev(e->name,ab,sizeof(ab));
        hola_sb_addf(&s,"%s = %s\n", ab, e->name);
    }
    hola_tool_registry_snapshot_free(snap);
    return hola_sb_take(&s);
}

static char json_hint(const char *t) {
    if (!t) return 's';
    if (!strcmp(t,"string")) return 's';
    if (!strcmp(t,"integer")) return 'i';
    if (!strcmp(t,"number")) return 'f';
    if (!strcmp(t,"boolean")) return 'b';
    if (!strcmp(t,"array")) return 'a';
    if (!strcmp(t,"object")) return 'o';
    return 's';
}

/* Native tool calling (the OpenAI-style `tools` request parameter) already
 * carries every tool's full schema, so repeating the descriptions in the
 * system prompt only doubles the per-call token cost - with ~160 tools
 * that was ~30 KB duplicated on every request. The textual table and the
 * abbreviation dict are only emitted for the text-based parsers, where the
 * model has no other way to learn the tool list. */
static bool tools_are_native(const hola_tool_call_parser_t *parser) {
    return !parser || *parser == HOLA_TOOL_CALL_PARSER_OPENAI;
}

static char *build_tools(const hola_tool_registry_t *reg, const hola_tool_call_parser_t *parser) {
    hola_sb_t s; hola_sb_init(&s);
    if (!reg) { hola_sb_addf(&s,"%stools: count=0\n", SM); return hola_sb_take(&s); }
    size_t cnt=0;
    hola_tool_entry_t **snap=hola_tool_registry_snapshot((hola_tool_registry_t*)reg,&cnt);
    hola_sb_addf(&s,"%stools: count=%zu", SM, cnt);
    if (tools_are_native(parser)) {
        hola_sb_add(&s," native\nTool schemas are supplied through the API tools parameter.\n");
        hola_tool_registry_snapshot_free(snap);
        return hola_sb_take(&s);
    }
    if (parser && *parser != HOLA_TOOL_CALL_PARSER_OPENAI) {
        const char *pn[]={"openai","xml","json","hermes","qwen"};
        int pi=(int)*parser; if (pi>=0&&pi<5) hola_sb_addf(&s," parser=%s", pn[pi]);
    }
    hola_sb_addn(&s,"\n",1);
    for (size_t i=0;i<cnt;i++) {
        hola_tool_entry_t *e=snap[i]; if (!e||!e->name) continue;
        char ab[4]; make_abbrev(e->name,ab,sizeof(ab));
        const char *desc=(e->schema&&e->schema->description)?e->schema->description:"";
        hola_sb_t p; hola_sb_init(&p);
        if (e->schema && e->schema->parameters) {
            cJSON *props=cJSON_GetObjectItem(e->schema->parameters,"properties");
            cJSON *req=cJSON_GetObjectItem(e->schema->parameters,"required");
            if (props) { cJSON *item; cJSON_ArrayForEach(item, props) {
                const char *pn2=item->string;
                cJSON *pt=cJSON_GetObjectItem(item,"type");
                char h=json_hint(pt?pt->valuestring:"string");
                bool rq=false;
                if (req) { cJSON *r; cJSON_ArrayForEach(r,req) { if (r->valuestring&&!strcmp(r->valuestring,pn2)) { rq=true; break; } } }
                if (p.len>0) hola_sb_addn(&p," ",1);
                hola_sb_addf(&p,"%s%c%s", pn2, h, rq?"*":"?");
            }}
        }
        hola_sb_addf(&s,"%s | %s | %s | %s\n", e->name, ab, desc, p.data?p.data:"");
        hola_sb_free(&p);
    }
    if (parser && *parser != HOLA_TOOL_CALL_PARSER_OPENAI) {
        hola_sb_addf(&s,"%stool_format\n", SM);
        if (*parser==HOLA_TOOL_CALL_PARSER_XML || *parser==HOLA_TOOL_CALL_PARSER_HERMES) {
            hola_sb_add(&s,"When you call a tool, output one XML block:\n");
            hola_sb_add(&s,"<tool_call>\n{\"name\": \"TOOL_NAME\", \"arguments\": {\"arg1\": \"value1\"}}\n");
            hola_sb_add(&s,"Replace TOOL_NAME. No prose outside the block.\n");
        } else if (*parser==HOLA_TOOL_CALL_PARSER_JSON) {
            hola_sb_add(&s,"When you call a tool, output a JSON object:\n");
            hola_sb_add(&s,"{\"name\": \"TOOL_NAME\", \"arguments\": {...}}\n");
        } else if (*parser==HOLA_TOOL_CALL_PARSER_QWEN) {
            hola_sb_add(&s,"When you call a tool, use Qwen XML blocks:\n");
            hola_sb_add(&s,"<function=TOOL_NAME><parameter=arg1>val</parameter></function>\n");
        }
    }
    hola_tool_registry_snapshot_free(snap);
    return hola_sb_take(&s);
}

static char *build_graph(const hola_knowledge_graph_t *g) {
    hola_sb_t s; hola_sb_init(&s);
    if (!g || g->node_count==0) {
        char b[128]; snprintf(b,sizeof(b),"%sgraph: nodes=0 edges=0 version=%d\n", SM, HOLA_GRAPH_SCHEMA_VERSION);
        hola_sb_free(&s);
        return strdup(b);
    }
    char *out = hola_graph_emit(g);
    hola_sb_free(&s);
    return out;
}

static char *build_context(const char *root) {
    hola_sb_t s; hola_sb_init(&s);
    hola_sb_addf(&s,"%scontext\n", SM);
    if (root) { char *c=hola_prompt_build_context_files(root,true); if (c&&c[0]) hola_sb_add(&s,c); free(c); }
    return hola_sb_take(&s);
}

static void hash8(const char *c, char *out) { char f[65]; hola_hpl_sha256_hex(c,f); memcpy(out,f,8); out[8]=0; }

static const char *detect_lang(const char *p) {
    const char *d=strrchr(p,'.');
    if (!d) return "";
    if (!strcmp(d,".c")||!strcmp(d,".h")) return "c";
    if (!strcmp(d,".py")) return "py";
    if (!strcmp(d,".md")) return "md";
    if (!strcmp(d,".zsh")||!strcmp(d,".sh")) return "zsh";
    if (!strcmp(d,".json")) return "json";
    return "";
}

static char *build_files(const hola_prompt_file_t *files, size_t n) {
    hola_sb_t s; hola_sb_init(&s);
    hola_sb_addf(&s,"%sfiles: count=%zu\n", SM, n);
    for (size_t i=0;i<n;i++) {
        const hola_prompt_file_t *f=&files[i]; if (!f->path) continue;
        char *content = f->content ? strdup(f->content) : NULL;
        if (!content) { FILE *fp=fopen(f->path,"r"); if (fp) {
            fseek(fp,0,SEEK_END); long sz=ftell(fp); fseek(fp,0,SEEK_SET);
            content=malloc((size_t)sz+1); if (content) { size_t rd=fread(content,1,(size_t)sz,fp); content[rd]=0; } fclose(fp); } }
        if (!content) { hola_sb_addf(&s,"## %s [error: unable to read]\n", f->path); continue; }
        char h[9]; hash8(content,h);
        int st=f->start_line>0?f->start_line:1, ed=f->end_line>0?f->end_line:0;
        const char *lg=detect_lang(f->path);
        if (ed>0) hola_sb_addf(&s,"## %s [hash=%s] [lines=%d-%d] [lang=%s]\n",f->path,h,st,ed,lg);
        else hola_sb_addf(&s,"## %s [hash=%s] [lang=%s]\n",f->path,h,lg);
        size_t cl=strlen(content);
        if (cl>CTX_MAX_CHARS) { size_t hd=hola_utf8_sanitize(content,cl,CTX_MAX_CHARS/2,HOLA_UTF_FLOOR);
            size_t ts=hola_utf8_sanitize(content,cl,cl-CTX_MAX_CHARS/2,HOLA_UTF_CEIL);
            hola_sb_addf(&s,"%.*s\n[...truncated %zu chars...]\n%s\n",(int)hd,content,cl-CTX_MAX_CHARS,content+ts);
        } else { hola_sb_add(&s,content); if (cl>0&&content[cl-1]!='\n') hola_sb_addn(&s,"\n",1); }
        free(content);
    }
    return hola_sb_take(&s);
}

static char *build_memory(const hola_project_memory_t *m) {
    hola_sb_t s; hola_sb_init(&s);
    if (!m) { hola_sb_addf(&s,"%smemory: count=0\n", SM); return hola_sb_take(&s); }
    unsigned cnt=0;
    if (m->model&&m->model[0]) cnt++;
    if (m->verify_command&&m->verify_command[0]) cnt++;
    if (m->project_md&&m->project_md[0]) cnt++;
    hola_sb_addf(&s,"%smemory: count=%u\n", SM, cnt);
    if (m->model&&m->model[0]) hola_sb_addf(&s,"model = %s\n", m->model);
    if (m->verify_command&&m->verify_command[0]) hola_sb_addf(&s,"verify_cmd = %s\n", m->verify_command);
    if (m->project_md&&m->project_md[0]) { char b[257]; strncpy(b,m->project_md,256); b[256]=0; hola_sb_addf(&s,"project_notes = %s\n", b); }
    return hola_sb_take(&s);
}

static char *build_plan(const char *plan) {
    hola_sb_t s; hola_sb_init(&s);
    if (!plan||!plan[0]) { hola_sb_addf(&s,"%splan: tasks=0\n", SM); return hola_sb_take(&s); }
    unsigned t=0,a=0; const char *p=plan;
    while ((p=strchr(p,'['))) { if (p[1]&&p[2]==']') { t++; if (p[1]=='~') a++; } p++; }
    hola_sb_addf(&s,"%splan: tasks=%u active=%u\n", SM, t, a);
    hola_sb_add(&s,plan); size_t pl=strlen(plan); if (pl>0&&plan[pl-1]!='\n') hola_sb_addn(&s,"\n",1);
    return hola_sb_take(&s);
}

static char *build_session(const hola_prompt_input_t *in) {
    hola_sb_t s; hola_sb_init(&s);
    hola_sb_addf(&s,"%ssession\n", SM);
    /* Wall-clock timestamps change on every process invocation and break
     * cross-session prefix reuse for local KV caches. Session IDs already
     * provide uniqueness when callers need it. */
    if (in->session_id) hola_sb_addf(&s,"id = %s\n", in->session_id);
    if (in->model) hola_sb_addf(&s,"model = %s\n", in->model);
    if (in->provider_name) hola_sb_addf(&s,"provider = %s\n", in->provider_name);
    return hola_sb_take(&s);
}

static char *build_task(const char *prompt) {
    hola_sb_t s; hola_sb_init(&s);
    hola_sb_addf(&s,"%stask\n", SM);
    if (prompt) { hola_sb_add(&s,prompt); size_t l=strlen(prompt); if (l>0&&prompt[l-1]!='\n') hola_sb_addn(&s,"\n",1); }
    return hola_sb_take(&s);
}

static void norm_ws(char *t) {
    if (!t) return;
    char *r=t,*w=t; int nl=0;
    while (*r) { if (*r=='\n') { nl++; if (nl<=2) *w++=*r; } else { nl=0; *w++=*r; } r++; }
    *w=0;
}

/* === Main compilation === */
hola_prompt_tiers_t *hola_hpl_compile(const hola_prompt_input_t *in, char **err) {
    if (err) *err=NULL;
    if (!in) { if (err) *err=strdup("NULL input"); return NULL; }
    if (!in->user_prompt) { if (err) *err=strdup("NULL user_prompt"); return NULL; }
    hola_prompt_tiers_t *T=calloc(1,sizeof(*T));
    if (!T) { if (err) *err=strdup("calloc failed"); return NULL; }

    const hola_tool_call_parser_t *parser = in->config ? &in->config->tool_call_parser : NULL;
    const char *root = in->config ? in->config->project_root : NULL;

    /* Stage 1: COLLECT */
    char *identity=build_identity(in), *env=build_env();
    char *dict=tools_are_native(parser) ? strdup("") : build_dict(in->registry);
    char *tools=build_tools(in->registry,parser), *graph=build_graph(in->graph);
    char *context=build_context(root), *files=build_files(in->files,in->file_count);
    char *memory=build_memory(in->memory), *plan=build_plan(in->plan_text);
    char *session=build_session(in), *task=build_task(in->user_prompt);

    /* Stage 6: COMPRESS */
    norm_ws(identity); norm_ws(env); norm_ws(dict); norm_ws(tools);
    norm_ws(graph); norm_ws(context); norm_ws(files); norm_ws(memory);
    norm_ws(plan); norm_ws(session); norm_ws(task);

    /* Stage 7: HASH */
    hola_sb_t t0; hola_sb_init(&t0);
    hola_sb_add(&t0,identity); hola_sb_add(&t0,env); hola_sb_add(&t0,dict); hola_sb_add(&t0,tools);
    hola_hpl_sha256_hex(t0.data ? t0.data : "", T->tier0_hash);
    hola_sb_t t1; hola_sb_init(&t1);
    hola_sb_add(&t1,graph); hola_sb_add(&t1,context); hola_sb_add(&t1,files);
    hola_hpl_sha256_hex(t1.data ? t1.data : "", T->tier1_hash);

    /* Stage 8: EMIT */
    char *header=build_header(in, T->tier0_hash, T->tier1_hash);
    if (in->minimal_mode) {
        hola_sb_t a; hola_sb_init(&a); hola_sb_add(&a,header); hola_sb_add(&a,tools); T->tier0=hola_sb_take(&a);
        T->tier1=strdup("");
        hola_sb_t b; hola_sb_init(&b); hola_sb_add(&b,task); T->tier2=hola_sb_take(&b);
    } else {
        hola_sb_t a; hola_sb_init(&a);
        hola_sb_add(&a,header); hola_sb_add(&a,identity); hola_sb_add(&a,env); hola_sb_add(&a,dict); hola_sb_add(&a,tools);
        T->tier0=hola_sb_take(&a);
        hola_sb_t b; hola_sb_init(&b);
        hola_sb_add(&b,graph); hola_sb_add(&b,context); hola_sb_add(&b,files);
        T->tier1=hola_sb_take(&b);
        hola_sb_t c; hola_sb_init(&c);
        hola_sb_add(&c,memory); hola_sb_add(&c,plan); hola_sb_add(&c,session); hola_sb_add(&c,task);
        T->tier2=hola_sb_take(&c);
    }
    hola_sb_t full; hola_sb_init(&full);
    hola_sb_add(&full,T->tier0); hola_sb_add(&full,T->tier1); hola_sb_add(&full,T->tier2);
    T->full=hola_sb_take(&full);

    T->budget.tier0_tokens=hola_hpl_estimate_tokens(T->tier0);
    T->budget.tier1_tokens=hola_hpl_estimate_tokens(T->tier1);
    T->budget.tier2_tokens=hola_hpl_estimate_tokens(T->tier2);

    free(header); free(identity); free(env); free(dict); free(tools);
    free(graph); free(context); free(files); free(memory);
    free(plan); free(session); free(task);
    hola_sb_free(&t0); hola_sb_free(&t1);
    return T;
}

/* hola_prompt_tiers_free is implemented in prompt_builder.c */
