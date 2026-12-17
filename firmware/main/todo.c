#include "todo.h"
#include "esp_attr.h"
#include "esp_crc.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal_epd.h"
#include "nvs.h"
#include "sw1.h"
#include "wifi_pull.h"
#include <string.h>
#include <stdio.h>

#define SLOT_SIZE 0xc000
#define TAG "TODO"

typedef struct {
    char token[33];
    uint32_t crc;
    uint8_t count, done, dirty, slot, active;
} task_state_t;

static task_state_t state;
static bool loaded;
static RTC_DATA_ATTR bool hidden;

static bool save(const task_state_t *next)
{
    if (!memcmp(next,&state,sizeof(state))) return true;
    nvs_handle_t h;
    esp_err_t err=nvs_open("eink_cfg",NVS_READWRITE,&h);
    if (err==ESP_OK) {
        err=nvs_set_blob(h,"tasks1",next,sizeof(*next));
        if (err==ESP_OK) err=nvs_commit(h);
        nvs_close(h);
    }
    if (err!=ESP_OK) {
        ESP_LOGE(TAG,"Task save failed: %s",esp_err_to_name(err));
        return false;
    }
    state=*next;
    return true;
}

bool todo_active(void)
{
    if (!loaded) {
        nvs_handle_t h;
        if (nvs_open("eink_cfg",NVS_READONLY,&h)==ESP_OK) {
            size_t n=sizeof(state);
            if (nvs_get_blob(h,"tasks1",&state,&n)!=ESP_OK || n!=sizeof(state) ||
                !state.count || state.count>TODO_LIMIT || state.slot>1 || state.token[32])
                memset(&state,0,sizeof(state));
            nvs_close(h);
        }
        loaded=true;
    }
    return state.active;
}

bool todo_visible(void) { return todo_active() && !hidden; }
void todo_hide(void) { hidden=true; }

void todo_stop(void)
{
    if (!todo_active()) return;
    task_state_t next=state;
    next.active=0;
    hidden=true;
    save(&next);
}

static const esp_partition_t *cache(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA,0x40,"tasks");
}

bool todo_install(const cJSON *manifest,const uint8_t *image)
{
    const char *token=cJSON_GetStringValue(cJSON_GetObjectItem(manifest,"id"));
    double count=cJSON_GetNumberValue(cJSON_GetObjectItem(manifest,"count"));
    double done=cJSON_GetNumberValue(cJSON_GetObjectItem(manifest,"done"));
    double crc=cJSON_GetNumberValue(cJSON_GetObjectItem(manifest,"crc"));
    if (!token || strlen(token)!=32 || strspn(token,"0123456789abcdef")!=32 ||
        !(count>=1 && count<=TODO_LIMIT) || count!=(int)count ||
        !(done>=0 && done<(1u<<(int)count)) || done!=(int)done ||
        crc!=esp_crc32_le(0,image,TODO_BYTES)) return false;
    todo_active();
    if (state.dirty) return false;
    const esp_partition_t *p=cache();
    if (!p || p->size<2*SLOT_SIZE) return false;
    task_state_t next={.count=count,.done=done,.active=1,.crc=crc,.slot=state.slot};
    strlcpy(next.token,token,sizeof(next.token));
    if (state.crc!=next.crc || !state.count) {
        next.slot^=1;
        size_t offset=next.slot*SLOT_SIZE;
        if (esp_partition_erase_range(p,offset,SLOT_SIZE)!=ESP_OK ||
            esp_partition_write(p,offset,image,TODO_BYTES)!=ESP_OK) return false;
    }
    if (!save(&next)) return false;
    hidden=false;
    return true;
}

// Only send updates to a Studio that recognizes this random publication ID.
esp_err_t todo_upload(const char *base_url)
{
    todo_active();
    if (!state.dirty) return ESP_OK;
    char url[272],body[100];
    snprintf(url,sizeof(url),"%s/frame/tasks",base_url);
    snprintf(body,sizeof(body),"{\"id\":\"%s\",\"changed\":%u,\"done\":%u}",
             state.token,state.dirty,state.done);
    esp_http_client_config_t cfg={.url=url,.method=HTTP_METHOD_POST,.timeout_ms=5000,
                                  .disable_auto_redirect=true};
    esp_http_client_handle_t client=esp_http_client_init(&cfg);
    if (!client) return ESP_ERR_NO_MEM;
    esp_http_client_set_header(client,"Content-Type","application/json");
    esp_http_client_set_post_field(client,body,strlen(body));
    esp_err_t err=esp_http_client_perform(client);
    int status=esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    if (err!=ESP_OK || status!=204) return ESP_FAIL;
    task_state_t next=state;
    next.dirty=0;
    if (!save(&next)) return ESP_FAIL;
    wifi_pull_invalidate_frame();
    return ESP_OK;
}

static uint8_t *read_image(void)
{
    const esp_partition_t *p=cache();
    if (!p) return NULL;
    uint8_t *image=heap_caps_malloc(TODO_BYTES,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if (!image) return NULL;
    if (esp_partition_read(p,state.slot*SLOT_SIZE,image,TODO_BYTES)!=ESP_OK ||
        esp_crc32_le(0,image,TODO_BYTES)!=state.crc) {
        heap_caps_free(image);
        return NULL;
    }
    return image;
}

static bool show(int selected,bool failed)
{
    uint8_t *image=read_image();
    if (!image) {
        ESP_LOGE(TAG,"Cannot load task image, slot=%u",state.slot);
        return false;
    }
    todo_render(image,state.count,state.done,selected,state.dirty,failed);
    int64_t start=esp_timer_get_time();
    hal_epd_display_mono(image);
    ESP_LOGI(TAG,"Task display row=%d in %lld ms",selected+1,(esp_timer_get_time()-start)/1000);
    heap_caps_free(image);
    hidden=false;
    for (int i=0; i<250 && !gpio_get_level(PIN_WAKE_BUTTON); i++) vTaskDelay(pdMS_TO_TICKS(20));
    return true;
}

bool todo_restore(void)
{
    return todo_active() && show(-1,false);
}

task_action_t todo_edit(void)
{
    int selected=first_open(state.count,state.done);
    task_action_t result=TASK_CANCEL;
    bool failed=false;
    if (!show(selected,false)) return result;
    int64_t idle=esp_timer_get_time()+20000000, batch=0;
    sw1_state_t button={0};
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10));
        int64_t now=esp_timer_get_time();
        bool down=!gpio_get_level(PIN_WAKE_BUTTON);
        sw1_action_t action=sw1_poll(&button,down,now);
        if (action==SW1_STATUS) { result=TASK_STATUS; break; }
        if (down || button.pressed_at) continue;
        if (action==SW1_TAP || action==SW1_HOLD) {
            task_action_t gesture=task_action(button.duration);
            ESP_LOGI(TAG,"SW1 edit held=%lld ms row=%d",(long long)(button.duration/1000),selected+1);
            if (gesture==TASK_TAP) {
                selected=(selected+1)%state.count;
                batch=now+650000;
                continue;
            }
            if (gesture!=TASK_HOLD) { result=gesture; break; }
            if (!batch) {
                task_state_t next=state;
                next.done^=1u<<selected;
                next.dirty|=1u<<selected;
                failed=!save(&next);
                break;
            }
            batch=now;  // First show the new row, never commit an unseen selection.
        }
        if (batch && now>=batch) {
            if (!show(selected,false)) break;
            batch=0;
            idle=esp_timer_get_time()+20000000;
        } else if (!batch && now>=idle) break;
    }
    if (result!=TASK_STATUS) show(-1,failed);
    return result;
}
