/* SPDX-License-Identifier: LicenseRef-Kiikoread-Personal-Study-1.0
 * 中文：Flash只读字典二分查询，语言标记原子更新；无设备I/O。
 *      koko：增加繁体中文。只转换白名单里的只读界面字面量（英文字典键与 Readest/云同步页），
 *      书名、正文、路径等 RAM 数据原样返回；转换结果按指针缓存在 PSRAM，返回的指针长期有效。
 * English: Binary lookup in a flash-only catalog, with an atomic locale flag; no device IO.
 *      koko: adds Traditional Chinese. Only allowlisted readonly UI literals convert (English-catalog keys
 *      plus the Readest/cloud pages); RAM data such as titles, text and paths is returned unchanged.
 *      Results are cached by pointer in PSRAM, so returned pointers stay valid.
 */
#include "ui_locale.h"
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#elif defined(KIIKO_LOCALE_TEST)
extern bool ui_locale_test_readonly(const void *text);
#endif
static atomic_bool s_english, s_traditional;
typedef struct {const char *zh,*en;} ui_locale_pair_t;
#include "ui_locale_catalog.inc"
#include "ui_locale_hant.inc"
void ui_locale_set_english(bool value){atomic_store_explicit(&s_english,value,memory_order_relaxed);}
bool ui_locale_english(void){return atomic_load_explicit(&s_english,memory_order_relaxed);}
void ui_locale_set_traditional(bool value){atomic_store_explicit(&s_traditional,value,memory_order_relaxed);}
bool ui_locale_traditional(void){return atomic_load_explicit(&s_traditional,memory_order_relaxed);}

static const ui_locale_pair_t *find_pair(const ui_locale_pair_t *pairs,size_t count,const char *text){
    size_t lo=0,hi=count;
    while(lo<hi){size_t mid=lo+(hi-lo)/2;int order=strcmp(text,pairs[mid].zh);
        if(!order)return &pairs[mid];
        if(order<0)hi=mid;else lo=mid+1;
    }
    return NULL;
}

#ifdef ESP_PLATFORM
static bool hant_allowed(const char *text){
    // koko：与 koko45 一样，界面里所有含汉字的固件字面量都转繁体（只有 DROM 字面量会走到这里，书名与正文不受影响）。
    // koko: like koko45, convert every firmware literal containing Han text (only DROM literals reach here; titles and book text are untouched).
    for(const unsigned char *p=(const unsigned char*)text;*p;++p)if(*p>=0xe3&&*p<=0xe9)return true;
    return false;
}

static uint16_t hant_char(uint16_t cp){
    size_t lo=0,hi=sizeof(s_hant_chars)/sizeof(s_hant_chars[0]);
    while(lo<hi){size_t mid=lo+(hi-lo)/2;
        if(s_hant_chars[mid][0]==cp)return s_hant_chars[mid][1];
        if(s_hant_chars[mid][0]<cp)lo=mid+1;else hi=mid;
    }
    return cp;
}

// 逐字原地转换（只替换3字节BMP汉字，长度不变）；没有变化返回NULL。
// Per-character conversion of 3-byte BMP Han only (length preserved); NULL when nothing changes.
static char *hant_convert(const char *text){
    // 先整词换台湾用语（可变长），其余逐字转换；没有变化返回NULL。
    // Taiwan words first (length may change), then per character; NULL when nothing changes.
    size_t length=strlen(text);
    char *out=heap_caps_malloc(length*2+1,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!out)return NULL;
    size_t used=0;bool changed=false;
    for(size_t i=0;i<length;){
        const unsigned char *p=(const unsigned char*)text+i;
        if((p[0]&0xf0)==0xe0){
            bool word=false;
            for(size_t w=0;w<sizeof(s_hant_words)/sizeof(s_hant_words[0]);++w){
                size_t n=strlen(s_hant_words[w].zh),m=strlen(s_hant_words[w].en);
                if(n<=length-i&&!memcmp(text+i,s_hant_words[w].zh,n)&&used+m<=length*2){
                    memcpy(out+used,s_hant_words[w].en,m);used+=m;i+=n;word=changed=true;break;
                }
            }
            if(word)continue;
        }
        if(i+2<length+0&&(p[0]&0xf0)==0xe0&&(p[1]&0xc0)==0x80&&(p[2]&0xc0)==0x80){
            uint16_t cp=(uint16_t)(((p[0]&0x0f)<<12)|((p[1]&0x3f)<<6)|(p[2]&0x3f));
            uint16_t to=hant_char(cp);
            if(to!=cp&&to>=0x800){
                out[used]=(char)(0xe0|(to>>12));out[used+1]=(char)(0x80|((to>>6)&0x3f));out[used+2]=(char)(0x80|(to&0x3f));
                changed=true;
            }else memcpy(out+used,p,3);
            used+=3;i+=3;continue;
        }
        out[used++]=text[i++];
    }
    out[used]=0;
    if(!changed){heap_caps_free(out);return NULL;}
    return out;
}

#define HANT_CACHE_SLOTS 4096
typedef struct {const char *key,*value;} hant_slot_t;
static hant_slot_t *s_cache;
static portMUX_TYPE s_cache_lock=portMUX_INITIALIZER_UNLOCKED;

static size_t slot_of(const char *key){uintptr_t v=(uintptr_t)key;v^=v>>13;v*=0x9e3779b1u;return (size_t)(v>>7)&(HANT_CACHE_SLOTS-1);}

static const char *cache_get(const char *key){
    const char *value=NULL;
    portENTER_CRITICAL(&s_cache_lock);
    if(s_cache)for(size_t i=slot_of(key),n=0;n<HANT_CACHE_SLOTS;i=(i+1)&(HANT_CACHE_SLOTS-1),++n){
        if(!s_cache[i].key)break;
        if(s_cache[i].key==key){value=s_cache[i].value;break;}
    }
    portEXIT_CRITICAL(&s_cache_lock);
    return value;
}

// 插入成功返回存入值；表满或已被其他任务先插入时返回已有值或原文。
// Return the stored value; on a full table or a lost race, return the existing value or the original.
static const char *cache_put(const char *key,const char *value){
    const char *stored=NULL;
    portENTER_CRITICAL(&s_cache_lock);
    if(s_cache)for(size_t i=slot_of(key),n=0;n<HANT_CACHE_SLOTS;i=(i+1)&(HANT_CACHE_SLOTS-1),++n){
        if(s_cache[i].key==key){stored=s_cache[i].value;break;}
        if(!s_cache[i].key){s_cache[i].key=key;s_cache[i].value=value;stored=value;break;}
    }
    portEXIT_CRITICAL(&s_cache_lock);
    return stored;
}

static const char *hant(const char *text){
    if(!s_cache){
        hant_slot_t *table=heap_caps_calloc(HANT_CACHE_SLOTS,sizeof(hant_slot_t),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        if(!table)return text;
        portENTER_CRITICAL(&s_cache_lock);
        if(!s_cache){s_cache=table;table=NULL;}
        portEXIT_CRITICAL(&s_cache_lock);
        if(table)heap_caps_free(table);
    }
    const char *cached=cache_get(text);
    if(cached)return cached;
    const char *value=text;char *converted=NULL;
    if(hant_allowed(text)){
        const ui_locale_pair_t *pair=find_pair(s_hant_pairs,sizeof(s_hant_pairs)/sizeof(s_hant_pairs[0]),text);
        if(pair)value=pair->en;
        else if((converted=hant_convert(text)))value=converted;
    }
    const char *stored=cache_put(text,value);
    if(stored==value)return value;
    if(converted)heap_caps_free(converted);
    return stored?stored:text;
}
#endif

// koko：把 RAM 里的简体字逐字转繁体（输入法候选用）；非繁体模式不动。
// koko: convert simplified characters in a RAM buffer in place (IME candidates); untouched outside Traditional mode.
void ui_locale_hant_inplace(char *text){
#ifdef ESP_PLATFORM
    if(!text||ui_locale_english()||!ui_locale_traditional())return;
    size_t length=strlen(text);
    for(size_t i=0;i+2<length;){
        unsigned char *p=(unsigned char*)text+i;
        if((p[0]&0xf0)==0xe0&&(p[1]&0xc0)==0x80&&(p[2]&0xc0)==0x80){
            uint16_t cp=(uint16_t)(((p[0]&0x0f)<<12)|((p[1]&0x3f)<<6)|(p[2]&0x3f));
            uint16_t to=hant_char(cp);
            if(to!=cp&&to>=0x800){p[0]=(unsigned char)(0xe0|(to>>12));p[1]=(unsigned char)(0x80|((to>>6)&0x3f));p[2]=(unsigned char)(0x80|(to&0x3f));}
            i+=3;
        }else i+=p[0]<0x80?1:(p[0]<0xe0?2:(p[0]<0xf0?3:4));
    }
#else
    (void)text;
#endif
}

const char *ui_tr(const char *text){
    if(!text)return text;
    bool english=ui_locale_english();
#ifdef ESP_PLATFORM
    if(!english&&!ui_locale_traditional())return text;
    if(!esp_ptr_in_drom(text))return text;
    if(!english)return hant(text);
#elif defined(KIIKO_LOCALE_TEST)
    if(!english)return text;
    if(!ui_locale_test_readonly(text))return text;
#else
    return text;
#endif
    const ui_locale_pair_t *pair=find_pair(s_pairs,sizeof(s_pairs)/sizeof(s_pairs[0]),text);
    return pair?pair->en:text;
}
