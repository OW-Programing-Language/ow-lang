/* Generic POSIX system services for LLVM applications; no application logic. */
#define _POSIX_C_SOURCE 200809L
#include <json-c/json.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#define OW_FILE_LIMIT (4u * 1024u * 1024u)
#define OW_JSON_LIMIT (64u * 1024u * 1024u) /* large Gateway payloads */

const char *ow_sys_env(const char *name) { return name ? getenv(name) : NULL; }
void *ow_sys_read_text(const char *path) {
    FILE *f = path ? fopen(path, "rb") : NULL;
    if (!f) return NULL;
    char *buf = malloc(OW_FILE_LIMIT + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t n = fread(buf,1,OW_FILE_LIMIT+1,f);
    int bad = ferror(f) || n > OW_FILE_LIMIT || memchr(buf,0,n)!=NULL;
    fclose(f);
    if (bad) { free(buf); return NULL; }
    buf[n]=0; return buf;
}
int ow_sys_free(void *p) { free(p); return 0; }
int ow_sys_write_new(const char *path, const char *text) {
    if (!path || !text || strlen(text)>OW_FILE_LIMIT) return -1;
    int fd = open(path,O_WRONLY|O_CREAT|O_EXCL,0600);
    if (fd<0) return errno==EEXIST ? 0 : -1;
    FILE *f=fdopen(fd,"wb");
    if (!f) { close(fd); unlink(path); return -1; }
    size_t n=strlen(text);
    int ok=fwrite(text,1,n,f)==n;
    if (fclose(f)!=0) ok=0;
    if (!ok) { unlink(path); return -1; }
    return 1;
}
int ow_sys_mkdir(const char *path) {
    struct stat s;
    if (!path || !*path) return -1;
    if (mkdir(path,0700)==0) return 0;
    return errno==EEXIST && stat(path,&s)==0 && S_ISDIR(s.st_mode) ? 0 : -1;
}
int ow_sys_parse_int(const char *text) {
    char *end=NULL;
    if (!text || !*text) return INT_MIN;
    errno=0; long v=strtol(text,&end,10);
    return errno || *end || v<=INT_MIN || v>INT_MAX ? INT_MIN : (int)v;
}
void *ow_sys_format_int(int value) {
    char buf[32]; snprintf(buf,sizeof(buf),"%d",value); return strdup(buf);
}
double ow_sys_monotonic_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC,&ts)!=0) return -1.0;
    return ts.tv_sec*1000.0 + ts.tv_nsec/1000000.0;
}
int ow_sys_sleep_ms(int ms) {
    if (ms<0 || ms>60000) return -1;
    struct timespec ts={ms/1000,(ms%1000)*1000000L};
    while(nanosleep(&ts,&ts)!=0) if(errno!=EINTR)return -1;
    return 0;
}
/* POSIX process timezone, used only by the single-threaded native runtime.
 * Validate IANA file beneath the system zoneinfo tree before changing TZ. */
static int valid_zone(const char *zone) {
    if (!zone || !*zone || strlen(zone)>128 || zone[0]=='/' || strstr(zone,"..")) return 0;
    for(const char *p=zone;*p;p++) if(!((*p>='A'&&*p<='Z')||(*p>='a'&&*p<='z')||(*p>='0'&&*p<='9')||strchr("/_+-",*p)))return 0;
    char path[256]; snprintf(path,sizeof(path),"/usr/share/zoneinfo/%s",zone);
    struct stat s; return stat(path,&s)==0 && S_ISREG(s.st_mode);
}
void *ow_sys_calendar_date(const char *zone) {
    if(!valid_zone(zone))return NULL;
    const char *old=getenv("TZ"); char *saved=old?strdup(old):NULL;
    if(old&&!saved)return NULL;
    if(setenv("TZ",zone,1)!=0){free(saved);return NULL;}
    tzset(); time_t now=time(NULL); struct tm local;
    char buf[16]; int ok=localtime_r(&now,&local)!=NULL && strftime(buf,sizeof(buf),"%Y-%m-%d",&local)==10;
    if(saved){setenv("TZ",saved,1);free(saved);}else unsetenv("TZ");
    tzset(); return ok?strdup(buf):NULL;
}
void *ow_sys_utc_timestamp(void) {
    time_t now=time(NULL);struct tm t;char buf[32];
    return gmtime_r(&now,&t)&&strftime(buf,sizeof(buf),"%Y-%m-%dT%H:%M:%SZ",&t)?strdup(buf):NULL;
}
/* Validate source UTF-8 independently. json-c's UTF8 flag can reject valid
 * multi-byte characters following an escaped newline (e.g. inventory text).
 * Check continuation bytes, overlong encodings, surrogates and U+10FFFF.
 * The JSON grammar itself is still checked in strict mode by json-c. */
static int valid_utf8(const unsigned char *p) {
    while (*p) {
        unsigned c=*p++;
        if(c<0x80)continue;
        unsigned n, low=0x80, high=0xbf;
        if(c>=0xc2&&c<=0xdf)n=1;
        else if(c>=0xe0&&c<=0xef){n=2;if(c==0xe0)low=0xa0;if(c==0xed)high=0x9f;}
        else if(c>=0xf0&&c<=0xf4){n=3;if(c==0xf0)low=0x90;if(c==0xf4)high=0x8f;}
        else return 0;
        if(*p<low||*p>high)return 0;
        ++p;
        for(unsigned i=1;i<n;i++,p++)if(*p<0x80||*p>0xbf)return 0;
    }
    return 1;
}
/* Some json-c strict builds classify signed UTF-8 bytes as control
 * characters. Normalize validated non-ASCII string bytes into equivalent
 * JSON Unicode escapes before strict grammar parsing. Preserve existing
 * escapes; raw non-ASCII outside strings is invalid JSON. */
static char *json_ascii(const char *text) {
    size_t len=strlen(text);
    char *out=malloc(len*6+1); if(!out)return NULL;
    const unsigned char *p=(const unsigned char *)text;
    char *q=out; int quoted=0,escaped=0;
    while(*p) {
        unsigned c=*p++;
        if(c<128) {
            *q++=(char)c;
            if(quoted && escaped) escaped=0;
            else if(quoted && c=='\\') escaped=1;
            else if(c=='"') quoted=!quoted;
            continue;
        }
        if(!quoted||escaped){free(out);return NULL;}
        unsigned n,code;
        if(c<0xe0){n=1;code=c&0x1f;}
        else if(c<0xf0){n=2;code=c&0xf;}
        else {n=3;code=c&7;}
        for(unsigned i=0;i<n;i++)code=(code<<6)|(*p++&0x3f);
        if(code<=0xffff){snprintf(q,7,"\\u%04x",code);q+=6;}
        else {
            code-=0x10000;
            snprintf(q,13,"\\u%04x\\u%04x",0xd800+(code>>10),0xdc00+(code&0x3ff));q+=12;
        }
    }
    *q=0;return out;
}
/* Owned JSON root, borrowed child handles. Strict parser, bounded depth/input. */
void *ow_sys_json_parse(const char *text) {
    if(!text || strlen(text)>OW_JSON_LIMIT || !valid_utf8((const unsigned char *)text))return NULL;
    char *normalized=json_ascii(text);if(!normalized)return NULL;
    struct json_tokener *t=json_tokener_new_ex(64); if(!t){free(normalized);return NULL;}
    json_tokener_set_flags(t,JSON_TOKENER_STRICT);
    struct json_object *v=json_tokener_parse_ex(t,normalized,(int)strlen(normalized)+1);
    if(json_tokener_get_error(t)!=json_tokener_success){if(v)json_object_put(v);v=NULL;}
    json_tokener_free(t);free(normalized);return v;
}
void *ow_sys_json_get(void *obj,const char *key) {
    struct json_object *v=NULL;
    return obj&&key&&json_object_is_type(obj,json_type_object)&&json_object_object_get_ex(obj,key,&v)?v:NULL;
}
void *ow_sys_json_at(void *obj,int index) {
    return obj&&index>=0&&json_object_is_type(obj,json_type_array)?json_object_array_get_idx(obj,(size_t)index):NULL;
}
int ow_sys_json_size(void *obj) {
    return obj&&json_object_is_type(obj,json_type_array)?(int)json_object_array_length(obj):-1;
}
int ow_sys_json_int(void *obj) {
    if(!obj||!json_object_is_type(obj,json_type_int))return INT_MIN;
    int64_t n=json_object_get_int64(obj);return n<=INT_MIN||n>INT_MAX?INT_MIN:(int)n;
}
const char *ow_sys_json_string(void *obj) {
    if(!obj||!json_object_is_type(obj,json_type_string))return NULL;
    const char *s=json_object_get_string(obj);
    return s&&strlen(s)==(size_t)json_object_get_string_len(obj)?s:NULL;
}
void *ow_sys_json_quote(const char *s) {
    if(!s)return NULL;
    struct json_object *v=json_object_new_string(s); if(!v)return NULL;
    char *copy=strdup(json_object_to_json_string_ext(v,JSON_C_TO_STRING_PLAIN));
    json_object_put(v);return copy;
}
int ow_sys_json_close(void *obj) { if(obj)json_object_put(obj); return 0; }
