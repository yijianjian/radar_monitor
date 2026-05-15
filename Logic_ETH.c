#include "logic_ETH.h"
#include "user_lwip.h"
#include "module_ETH.h"
#include "lwip/api.h"
#include "Module_Motor.h"
#include "Module_Encoder.h"
#include "Module_Timestamp.h"
#include "Module_Settings.h"
#include <string.h>
#include "Module_TempComp.h"
#include "Module_Detection.h"
#include "Module_Filter.h"
#include "module_device.h"
#include "Module_CAN.h"
#include "lwip/inet.h"
#include "util.h"
#include <ctype.h>
#include "netstring.h"
#include "jansson.h"
#include <stdio.h>
#include "sntp.h"
#include "Logic_Motor.h"

#include "timers.h"

#define FIRMWARE_VERSION "V2.1.1"
#define HARDWARE_VERSION "V3.0.0"

typedef enum {
  LDCP_SUCCESS = 0,
  LDCP_ERROR_INVALID_MESSAGE = -1,
  LDCP_ERROR_CHECKSUM_MISMATCH = -2,
  LDCP_ERROR_JSON_RPC_PARSE_ERROR = -32700,
  LDCP_ERROR_JSON_RPC_INVALID_REQUEST = -32600,
  LDCP_ERROR_JSON_RPC_METHOD_NOT_FOUND = -32601,
  LDCP_ERROR_JSON_RPC_INVALID_PARAMS = -32602,
  LDCP_ERROR_JSON_RPC_INTERNAL_ERROR = -32603
} ldcp_error_t;

typedef enum {
  LDCP_MESSAGE_BASIC,
  LDCP_MESSAGE_COMPOSITE
} ldcp_message_format_t;

#define RESPONSE_MESSAGE_BUFFERING_COUNT 8
#define RESPONSE_MESSAGE_BUFFER_SIZE 1024
#define REQUEST_MESSAGE_BUF_SIZE 1024

static ldcp_message_format_t message_format = LDCP_MESSAGE_COMPOSITE;
static QueueHandle_t response_message_queue = NULL;

 extern TimerHandle_t motor_control_timer;
 extern TimerHandle_t timer_control_timer;

static void logic_ETH_ServerThread(void* arg);
static void logic_ETH_ReceiveRequests(struct netconn* conn);
static void logic_ETH_OOB_ServerThread(void* arg);
static void logic_ETH_ConsumeRequestPart(const char* data, int data_length);
static void logic_ETH_ParseRequest(const char* request, int request_length);
static void logic_ETH_ParseRequestHeader(const char* header, int header_length,
                                            const char** key, int* key_length, const char** value, int* value_length);
static bool logic_ETH_ValidateRequestBody(const char* body, int body_length,
                                             uint16_t expected_checksum);
static void logic_ETH_ParseRequestBody(const char* body, int body_length);
static void logic_ETH_EncapsulateProtocolObject(json_t* object, char* buffer, int buffer_length,
                                                   char** message, int* message_length);
static ldcp_error_t logic_ETH_InvokeUserMethod(json_t* method, json_t* params,
                                            json_t* response_object);
static void logic_ETH_SendResponse(const char* response, int response_length);
static const char* logic_ETH_GetErrorMessage(ldcp_error_t error_code);
static const char* logic_ETH_GetDeviceStateMessage(uint8_t error_code);
static const char* logic_ETH_GetSampingRate(SamplingRateType sampling_rate);

void logic_ETH_init()
{
  json_object_seed(1);
  Module_ETH_Init();
  response_message_queue = xQueueCreate(RESPONSE_MESSAGE_BUFFERING_COUNT, sizeof(uint32_t[2]));
  sys_thread_new(NULL, logic_ETH_ServerThread, NULL, DEFAULT_THREAD_STACKSIZE , DEFAULT_THREAD_PRIO);
  sys_thread_new(NULL, logic_ETH_OOB_ServerThread, NULL, configMINIMAL_STACK_SIZE, osPriorityRealtime - osPriorityIdle);
}

static void logic_ETH_ServerThread(void* arg)
{
  while (true) {
    struct netconn* conn = netconn_new(NETCONN_TCP);
    ip_set_option(conn->pcb.ip, SOF_REUSEADDR);

    netconn_bind(conn, IP_ADDR_ANY, LDCP_PORT);
    netconn_listen(conn);

    while (true) {
      struct netconn* new_conn = NULL;
      err_t result = netconn_accept(conn, &new_conn);
      if (result == ERR_OK) {
        netconn_close(conn);
        netconn_delete(conn);

        sntp_setoperatingmode(SNTP_OPMODE_POLL);
        sntp_init();
        sntp_setserver(0, &new_conn->pcb.ip->remote_ip);
        
        logic_ETH_ReceiveRequests(new_conn);

        sntp_stop();
        
        netconn_close(new_conn);
        netconn_delete(new_conn);

        break;
      }
    }
  }
}

static void logic_ETH_OOB_ServerThread(void* arg)
{
  ip_addr_t target_address = { htonl(global_user_settings.oob_target_address) };

  struct netconn* conn = netconn_new(NETCONN_UDP);
  netconn_bind(conn, IP_ADDR_ANY, LDCP_PORT);
  netconn_connect(conn, &target_address, global_user_settings.oob_target_port);

  struct netbuf* buf = netbuf_new();
  while (true) {
    DeviceMeasurePacket* laser_scan_packet = NULL;
    xQueueReceive(laser_scan_packet_tx_queue, &laser_scan_packet, portMAX_DELAY);
    
    netbuf_ref(buf, laser_scan_packet, laser_scan_packet->BlockLength * 4 + 16);
    netconn_send(conn, buf);
  }
}

static void logic_ETH_ReceiveRequests(struct netconn* conn)
{
  ip_set_option(conn->pcb.ip, SOF_KEEPALIVE);
  tcp_nagle_disable(conn->pcb.tcp);

  netconn_set_recvtimeout(conn, 1);

  xQueueReset(response_message_queue);
  xQueueReset(notification_message_queue);

  struct netbuf* buf = NULL;
  while (true) {
    err_t result = netconn_recv(conn, &buf);
    if (result == ERR_TIMEOUT) {
      while (uxQueueMessagesWaiting(response_message_queue) > 0) {
        uint32_t queue_item[2];
        xQueueReceive(response_message_queue, queue_item, 0);
        netconn_write(conn, (void*)queue_item[0], queue_item[1], 0);
      }  
      while (uxQueueMessagesWaiting(notification_message_queue) > 0) {
        DeviceStatusPacket *device_status_packet = NULL;
        xQueueReceive(notification_message_queue, &device_status_packet, 0);
        netconn_write(conn, device_status_packet, sizeof(DeviceStatusPacket), 0);
      }
      continue;
    }
    else if (result == ERR_OK) {
      void* data = NULL;
      uint16_t length = 0;
      do {
        netbuf_data(buf, &data, &length);
        logic_ETH_ConsumeRequestPart((const char*)data, length);
      }
      while (netbuf_next(buf) >= 0);
      
      netbuf_delete(buf);
    }
    else
      break;
  }
}

static void logic_ETH_ConsumeRequestPart(const char* data, int data_length)
{
  static char request[REQUEST_MESSAGE_BUF_SIZE];
  static int index = 0;

  while (data_length > 0) {
    int count = (index + data_length < REQUEST_MESSAGE_BUF_SIZE) ? data_length : (REQUEST_MESSAGE_BUF_SIZE - index - 1);
    memcpy(request + index, data, count);

    data += count;
    data_length -= count;
    index += count;
    request[index] = '\0';

    char* context = NULL;
    char* token = strtok_r(request, "\r\n", &context);
    while (token != NULL) {
      int token_length = strlen(token);
      if (token + token_length == request + index) {
        if (token != request) {
          memmove(request, token, token_length + 1);
          index = token_length;
        }
        break;
      }
      else {
        logic_ETH_ParseRequest(request, token_length);
        token = strtok_r(NULL, "\r\n", &context);
      }
    }

    if (token == NULL || index == REQUEST_MESSAGE_BUF_SIZE - 1)
      index = 0;
  }
}

static void logic_ETH_ParseRequest(const char* request, int request_length)
{
  const char* body = NULL;
  int body_length = 0;

  if (request[0] == '{') {
    message_format = LDCP_MESSAGE_BASIC;

    body = request;
    body_length = request_length;
  }
  else if (isdigit(request[0])) {
    message_format = LDCP_MESSAGE_COMPOSITE;

    bool end_of_headers = false;
    int expected_checksum = INT_MAX;

    int count = 0;
    while (count < request_length) {
      const char* netstring_start = NULL;
      size_t netstring_length = 0;
      if (netstring_read((char*)(request + count), request_length - count, (char**)&netstring_start, &netstring_length) == 0) {
        if (netstring_length == 0)
          end_of_headers = true;
        else {
          if (!end_of_headers) {
            const char* key = NULL, *value = NULL;
            int key_length = 0, value_length = 0;
            logic_ETH_ParseRequestHeader(netstring_start, netstring_length,
                                            &key, &key_length, &value, &value_length);
            if (strncmp(key, "checksum", key_length) == 0)
              sscanf(value, "0x%04X", &expected_checksum);
          }
          else {
            bool body_validated = true;
            if (expected_checksum != INT_MAX)
              body_validated = logic_ETH_ValidateRequestBody(netstring_start, netstring_length, expected_checksum);
            if (body_validated)
              body = netstring_start, body_length = netstring_length;
            else
              body = netstring_start, body_length = 0;
          }
        }

        count = netstring_start - request + netstring_length + 1;
      }
      else
        break;
    }

    if (count != request_length)
      body = NULL, body_length = 0;
  }

  logic_ETH_ParseRequestBody(body, body_length);
}

static void logic_ETH_ParseRequestHeader(const char* header, int header_length,
                                            const char** key, int* key_length, const char** value, int* value_length)
{
  char* delimiter = strchr(header, '=');
  if (delimiter != NULL) {
    *key = header, *key_length = delimiter - header;
    *value = delimiter + 1, *value_length = header_length - *key_length - 1;
  }
}

static bool logic_ETH_ValidateRequestBody(const char* body, int body_length,
                                             uint16_t expected_checksum)
{
  uint16_t actual_checksum = Util_CalculateCRC16((uint8_t*)body, body_length);
  return (actual_checksum == expected_checksum);
}

static void logic_ETH_ParseRequestBody(const char* body, int body_length)
{
  json_t* response_object = json_pack("{sssnsn}", "jsonrpc", "2.0", "result", "error");
  ldcp_error_t ldcp_error = LDCP_SUCCESS;

  if (body == NULL)
    ldcp_error = LDCP_ERROR_INVALID_MESSAGE;
  else if (body_length == 0)
    ldcp_error = LDCP_ERROR_CHECKSUM_MISMATCH;
  else {
    json_error_t json_error;
    json_t* request_object = json_loadb(body, body_length, 0, &json_error);

    if (request_object) {
      json_t* method = json_object_get(request_object, "method");
      json_t* params = json_object_get(request_object, "params");
      json_t* id = json_object_get(request_object, "id");

      if (!method)
        ldcp_error = LDCP_ERROR_JSON_RPC_INVALID_REQUEST;
      else 
      {
        ldcp_error = logic_ETH_InvokeUserMethod(method, params, response_object);        
      }

      if (id)
        json_object_set_new(response_object, "id", json_copy(id));

      json_decref(request_object);
    }
    else
      ldcp_error = LDCP_ERROR_JSON_RPC_PARSE_ERROR;
  }

  if (ldcp_error != LDCP_SUCCESS && !json_object_get(response_object, "id"))
    json_object_set_new(response_object, "id", json_null());

  if (ldcp_error == LDCP_SUCCESS)
    json_object_del(response_object, "error");
  else {
    json_object_del(response_object, "result");
    json_object_set_new(response_object, "error", json_pack(
                      "{siss}", "code", ldcp_error, "message", logic_ETH_GetErrorMessage(ldcp_error)));
  }

  if (json_object_get(response_object, "id")) {
    static char response_message_buf[RESPONSE_MESSAGE_BUFFERING_COUNT][RESPONSE_MESSAGE_BUFFER_SIZE];
    static int buffer_index = 0;

    char* response = NULL;
    int response_length = 0;
    logic_ETH_EncapsulateProtocolObject(response_object,
      response_message_buf[buffer_index], RESPONSE_MESSAGE_BUFFER_SIZE, &response, &response_length);
    logic_ETH_SendResponse(response, response_length);

    buffer_index = (buffer_index + 1) % RESPONSE_MESSAGE_BUFFERING_COUNT;
  }

  json_decref(response_object);
}

static void logic_ETH_EncapsulateProtocolObject(json_t* object, char* buffer, int buffer_length,
                                                   char** message, int* message_length)
{
  if (message_format == LDCP_MESSAGE_BASIC) {
    *message_length = json_dumpb(object, buffer, buffer_length - 2, JSON_COMPACT);
    *message = buffer;
  }
  else {
    int json_length = json_dumpb(object, buffer + 32, buffer_length - 32 - 1 - 2, JSON_COMPACT);
    uint16_t checksum = Util_CalculateCRC16((uint8_t*)(buffer + 32), json_length);

    const char* format_string = "15:checksum=0x%04X,0:,%d";
    int leading_length = sprintf(buffer, format_string, checksum, json_length);
    sprintf(buffer + 32 - leading_length - 1, format_string, checksum, json_length);
    buffer[32 - 1] = ':';
    buffer[32 + json_length] = ',';

    *message = buffer + 32 - leading_length - 1;
    *message_length = leading_length + 1 + json_length + 1;
  }

  (*message)[(*message_length)++] = '\r';
  (*message)[(*message_length)++] = '\n';
}

static void logic_ETH_SendResponse(const char* response, int response_length)
{
  uint32_t queue_item[2] = { (uint32_t)response, response_length };
  xQueueSend(response_message_queue, queue_item, 0);
}

static ldcp_error_t logic_ETH_InvokeUserMethod(json_t* method, json_t* params,
                                            json_t* response_object)
{
  const char* method_name = json_string_value(method);
  if (strcmp(method_name, "device/queryInfo") == 0) {
    const char* entry = json_string_value(json_object_get(params, "entry"));
    if (entry) {
      if (strcmp(entry, "mode") == 0)
        json_object_set_new(response_object, "result", json_string("normal"));
      else if (strcmp(entry, "identity.model") == 0)
        json_object_set_new(response_object, "result", json_string("LT-I3"));
      else if (strcmp(entry, "identity.serial") == 0) {
        const char* serial_number = Module_Device_GetSerialNumber();
        if (!serial_number)
          serial_number = "";
        json_object_set_new(response_object, "result", json_string(serial_number));
      }
      else if (strcmp(entry, "identity.lot") == 0) {
        const char* lot_number = Module_Device_GetLotNumber();
        if (!lot_number)
          lot_number = "";
        json_object_set_new(response_object, "result", json_string(lot_number));
      }
      else if (strcmp(entry, "version.firmware") == 0)
        json_object_set_new(response_object, "result", json_string(FIRMWARE_VERSION));
      else if (strcmp(entry, "version.hardware") == 0)
        json_object_set_new(response_object, "result", json_string(HARDWARE_VERSION));
      else if (strcmp(entry, "status.state") == 0)
        json_object_set_new(response_object, "result",
          json_string(logic_ETH_GetDeviceStateMessage(global_device_state.saved_state_error)));
      else if (strcmp(entry, "motor.frequency") == 0)
        json_object_set_new(response_object, "result", json_real(Module_Motor_GetCurrentFrequency()));
      else if (strcmp(entry, "encoder.frequency") == 0)
        json_object_set_new(response_object, "result", json_real(Module_Encoder_GetCurrentFrequency()));
      else if (strcmp(entry, "rangefinder.receiver.temperature") == 0)
        json_object_set_new(response_object, "result", json_real(Module_TempComp_GetTemperature()));
      else
        return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
    }
    else
      return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
  }
  else if (strcmp(method_name, "device/readTimestamp") == 0)
    json_object_set_new(response_object, "result", json_integer(global_device_state.time));
  else if (strcmp(method_name, "device/resetTimestamp") == 0) {
    global_device_state.time = 0;//Module_Timestamp_ResetCounter();
    json_object_set_new(response_object, "result", json_integer(0));
  }
  else if (strcmp(method_name, "device/reboot") == 0)
    Module_Device_RebootToApplication();
  else if (strcmp(method_name, "device/rebootToBootloader") == 0)
    Module_Device_RebootToBootloader();
  else if (strcmp(method_name, "scan/startMeasurement") == 0) {
    Module_Motor_Enable(true);
    json_object_set_new(response_object, "result", json_integer(0));
  }
  else if (strcmp(method_name, "scan/stopMeasurement") == 0) {
    Module_Motor_Enable(false);
    json_object_set_new(response_object, "result", json_integer(0));
  }
  else if (strcmp(method_name, "scan/startStreaming") == 0) {
    global_user_settings.auto_start_streaming = true;;
    json_object_set_new(response_object, "result", json_integer(0));
  }
  else if (strcmp(method_name, "scan/stopStreaming") == 0) {
    global_user_settings.auto_start_streaming = false;;
    json_object_set_new(response_object, "result", json_integer(0));
  }
  else if (strcmp(method_name, "settings/get") == 0 || strcmp(method_name, "settings/read") == 0) {
    const char* entry = json_string_value(json_object_get(params, "entry"));
    if (entry) {
      if (strcmp(entry, "connectivity.network.ipv4.address") == 0) {
        static char ip_address[15 + 1];
        snprintf(ip_address, sizeof(ip_address),
          "%d.%d.%d.%d",
          (global_user_settings.ipv4_address >> 24) & 0xFF, (global_user_settings.ipv4_address >> 16) & 0xFF,
          (global_user_settings.ipv4_address >> 8) & 0xFF, global_user_settings.ipv4_address & 0xFF
        );
        json_object_set_new(response_object, "result", json_string(ip_address));
      }
      else if (strcmp(entry, "connectivity.network.ipv4.subnet") == 0) {
        static char subnet[15 + 1];
        snprintf(subnet, sizeof(subnet),
          "%d.%d.%d.%d",
          (global_user_settings.ipv4_subnet >> 24) & 0xFF, (global_user_settings.ipv4_subnet >> 16) & 0xFF,
          (global_user_settings.ipv4_subnet >> 8) & 0xFF, global_user_settings.ipv4_subnet & 0xFF
        );
        json_object_set_new(response_object, "result", json_string(subnet));
      }
      else if (strcmp(entry, "connectivity.network.ipv4.gateway") == 0) {
        static char gateway[15 + 1];
        snprintf(gateway, sizeof(gateway),
          "%d.%d.%d.%d",
          (global_user_settings.ipv4_gateway >> 24) & 0xFF, (global_user_settings.ipv4_gateway >> 16) & 0xFF,
          (global_user_settings.ipv4_gateway >> 8) & 0xFF, global_user_settings.ipv4_gateway & 0xFF
        );
        json_object_set_new(response_object, "result", json_string(gateway));
      }
      else if (strcmp(entry, "connectivity.network.hostName") == 0) {
        const char* host_name = global_user_settings.host_name;
        if (host_name)
          json_object_set_new(response_object, "result", json_string(host_name));
        else
          json_object_set_new(response_object, "result", json_string(""));
      }
      else if (strcmp(entry, "scan.frequency") == 0)
        json_object_set_new(response_object, "result", json_integer(global_user_settings.scan_frequency));
      else if (strcmp(entry, "scan.resolution") == 0)
        json_object_set_new(response_object, "result", json_string(logic_ETH_GetSampingRate(global_user_settings.sampling_rate)));     
      else if (strcmp(entry, "scan.timing.simulation.enabled") == 0)
        json_object_set_new(response_object, "result", json_boolean(global_user_settings.rangefinder_mode)); 
      else if (strcmp(entry, "read.encoder") == 0)
        json_object_set_new(response_object, "result", json_boolean(global_user_settings.encoder_mode));
      else if (strcmp(entry, "rangefinder.resolution")==0)
        json_object_set_new(response_object, "result", json_integer(global_user_settings.rangefinder_resolution));
      else if (strcmp(entry, "scan.angularOffset") == 0)
        json_object_set_new(response_object, "result", json_real(global_user_settings.zero_angle_offset));     
      else if (strcmp(entry, "filters.shadowFilter.enabled") == 0)
        json_object_set_new(response_object, "result", json_boolean(global_user_settings.shadow_filter_enabled));
      else if (strcmp(entry, "filters.shadowFilter.strength") == 0)
        json_object_set_new(response_object, "result", json_integer(global_user_settings.shadow_filter_strength));
      else if (strcmp(entry, "filters.shadowFilter.minRange") == 0)
        json_object_set_new(response_object, "result", json_integer(global_user_settings.shadow_filter_min_range));
      else if (strcmp(entry, "filters.shadowFilter.maxRange") == 0)
        json_object_set_new(response_object, "result", json_integer(global_user_settings.shadow_filter_max_range));
      else if (strcmp(entry, "transport.oob.enabled") == 0)
        json_object_set_new(response_object, "result", json_boolean(true));
      else if (strcmp(entry, "transport.oob.autoStartStreaming") == 0)
        json_object_set_new(response_object, "result", json_boolean(global_user_settings.auto_start_streaming));
      else if (strcmp(entry, "transport.oob.targetAddress") == 0) {
        static char target_address[15 + 1];
        snprintf(target_address, sizeof(target_address),
          "%d.%d.%d.%d",
          (global_user_settings.oob_target_address >> 24) & 0xFF, (global_user_settings.oob_target_address >> 16) & 0xFF,
          (global_user_settings.oob_target_address >> 8) & 0xFF, global_user_settings.oob_target_address & 0xFF
        );
        json_object_set_new(response_object, "result", json_string(target_address));
      }
      else if (strcmp(entry, "transport.oob.targetPort") == 0)
        json_object_set_new(response_object, "result", json_integer(global_user_settings.oob_target_port));
      else if (strcmp(entry, "APD.voltage") == 0)
        json_object_set_new(response_object, "result", json_real(Module_TempComp_GetVoltage()));
      else if (strcmp(entry, "APD.voltageOffset") == 0 || strcmp(entry, "rangefinder.receiver.sensitivity.automatic.coeffs.constant") == 0)
        json_object_set_new(response_object, "result", json_integer(global_user_settings.APD_voltage_offset));
      else if (strcmp(entry, "APD.voltageFactor") == 0 || strcmp(entry, "rangefinder.receiver.sensitivity.automatic.coeffs.linear") == 0)
        json_object_set_new(response_object, "result", json_real(global_user_settings.APD_voltage_factor));
      else if (strcmp(entry, "rangefinder.offset") == 0)
        json_object_set_new(response_object, "result", json_integer(global_user_settings.rangefinder_offset));
      else if (strcmp(entry, "rangefinder.intensityNormalizationHigherLimit") == 0)
        json_object_set_new(response_object, "result", json_integer(global_user_settings.intensity_normalization_higher_limit));
      else if (strcmp(entry, "rangefinder.normalization.intensity.scaleFactor1000x") == 0)
        json_object_set_new(response_object, "result", json_integer((int)(global_user_settings.intensity_factor * 1000 * 5000)));
      else if (strcmp(entry, "rangefinder.highReflectFixedValue") == 0)
        json_object_set_new(response_object, "result", json_integer(global_user_settings.high_reflect_fixed_value));
      else if (strcmp(entry, "rangefinder.highReflectMinIntensity") == 0)
        json_object_set_new(response_object, "result", json_integer(global_user_settings.high_reflect_min_intensity));
      else if (strcmp(entry, "rangefinder.whiteReflectMaxIntensity") == 0)
        json_object_set_new(response_object, "result", json_integer(global_user_settings.white_reflect_max_intensity));
      else if (strcmp(entry, "rangefinder.averaging.enabled") == 0)
        json_object_set_new(response_object, "result", json_boolean(global_user_settings.average_filter_enabled));
      else if (strcmp(entry, "rangefinder.receiver.intensity.threshold") == 0)
        json_object_set_new(response_object, "result", json_integer(global_user_settings.mask_intensity));
      else if (strcmp(entry, "rangefinder.mask.enabled") == 0)
        json_object_set_new(response_object, "result", json_boolean(global_user_settings.mask_enable));
      else if (strcmp(entry, "rangefinder.mask.minAngle") == 0)
        json_object_set_new(response_object, "result", json_real(global_user_settings.mask_min_angle));
      else if (strcmp(entry, "rangefinder.mask.maxAngle") == 0)
        json_object_set_new(response_object, "result", json_real(global_user_settings.mask_max_angle));
      else if (strcmp(entry, "rangefinder.mask.region") == 0)
      {
        int index = json_integer_value(json_object_get(params, "index"));
        if(index >= 0 && index < 4)                      
          json_object_set_new(response_object, "result", json_pack("{s:f,s:f,s:i}", "start_angle", global_user_settings.mask_region[index].start_angle, "stop_angle", global_user_settings.mask_region[index].stop_angle, "distance", global_user_settings.mask_region[index].mask_distance));         
        else
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
      }
      else if (strcmp(entry, "obstacleAvoidance.output.nonc") == 0)
        json_object_set_new(response_object, "result", json_boolean(global_user_settings.output_nonc));
      else if (strcmp(entry, "obstacleAvoidance.output.NpnOrPnp") == 0)
        json_object_set_new(response_object, "result", json_string(global_user_settings.npn_or_pnp));
      else if (strcmp(entry, "obstacleAvoidance.detection.enabled") == 0)
        json_object_set_new(response_object, "result", json_boolean(global_user_settings.detection_enabled));      
      else if (strcmp(entry, "can.node.id") == 0)
        json_object_set_new(response_object, "result", json_integer((int)(global_user_settings.node_id)));
      else if (strcmp(entry, "can.baudrate") == 0)
        json_object_set_new(response_object, "result", json_integer((int)(global_user_settings.can_baudrate)));
      else if (strcmp(entry, "can.area.mode") == 0)
        json_object_set_new(response_object, "result", json_integer((int)(global_user_settings.area_mode)));
      else if (strcmp(entry, "can.area.index") == 0)
        json_object_set_new(response_object, "result", json_integer((int)(global_user_settings.area_index)));
      else if (strcmp(entry, "rangefinder.calibration.range.lookupTable") == 0) {
        int block = json_integer_value(json_object_get(params, "block"));
        if (block < 0 || block >= CALIBRATION_TABLE_BLOCK_COUNT)
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        else {
          json_t* result_array = json_array();
          uint16_t offset_base = block * CALIBRATION_TABLE_BLOCK_SIZE;
          for (int i = 0; i < CALIBRATION_TABLE_BLOCK_SIZE; i++)
            json_array_append_new(result_array, json_integer(global_calibration_settings.calibration_table[i + offset_base]));
          json_object_set_new(response_object, "result", result_array);         
        }
      } 
      else
        return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
    }      
    else
      return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
  }
  else if (strcmp(method_name, "settings/set") == 0 || strcmp(method_name, "settings/write") == 0) {
    const char* entry = json_string_value(json_object_get(params, "entry"));
    const json_t* value = json_object_get(params, "value");
    if (entry && value) {
      if (strcmp(entry, "connectivity.network.ipv4.address") == 0) {
        in_addr_t ip_address = inet_addr(json_string_value(value));
        if (ip_address == IPADDR_NONE || ip_address == htonl(IPADDR_LOOPBACK) ||
            ip_address == IPADDR_ANY || ip_address == IPADDR_BROADCAST)
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        else {
          global_user_settings.ipv4_address = ntohl(ip_address);
          json_object_set_new(response_object, "result", json_integer(0));
        }
      }
      else if (strcmp(entry, "connectivity.network.ipv4.subnet") == 0) {
        in_addr_t subnet = inet_addr(json_string_value(value));
        if (subnet == IPADDR_NONE || subnet == htonl(IPADDR_LOOPBACK) ||
            subnet == IPADDR_ANY || subnet == IPADDR_BROADCAST)
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        else {
          global_user_settings.ipv4_subnet = ntohl(subnet);
          json_object_set_new(response_object, "result", json_integer(0));
        }
      }
      else if (strcmp(entry, "connectivity.network.ipv4.gateway") == 0) {
        in_addr_t gateway = inet_addr(json_string_value(value));
        if (gateway == IPADDR_NONE || gateway == htonl(IPADDR_LOOPBACK) ||
            gateway == IPADDR_ANY || gateway == IPADDR_BROADCAST)
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        else {
          global_user_settings.ipv4_gateway = ntohl(gateway);
          json_object_set_new(response_object, "result", json_integer(0));
        }
      }
      else if (strcmp(entry, "connectivity.network.hostName") == 0) {
        const char* host_name = json_string_value(value);
        if (!host_name || strlen(host_name) > HOST_NAME_LENGTH_MAX)
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        else {
          strncpy(global_user_settings.host_name, host_name, HOST_NAME_LENGTH_MAX + 1);
          json_object_set_new(response_object, "result", json_integer(0));
        }
      }
      else if (strcmp(entry, "scan.frequency") == 0) {
        int scan_frequency = json_integer_value(value);
        if (scan_frequency == 10 || scan_frequency == 15 || scan_frequency == 20 ||
          scan_frequency == 25 || scan_frequency == 30) {
          global_user_settings.scan_frequency = scan_frequency;
          json_object_set_new(response_object, "result", json_integer(0));
        }
        else
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
      }
      else if (strcmp(entry, "scan.resolution") == 0)
      {
        const char* sampling_rate_string = json_string_value(value);
        if(strcmp(sampling_rate_string, "15k") == 0) 
          global_user_settings.sampling_rate = SAMPLING_RATE_18K;
        else if(strcmp(sampling_rate_string, "30k") == 0) 
          global_user_settings.sampling_rate = SAMPLING_RATE_36K;
        else if(strcmp(sampling_rate_string, "60k") == 0) 
          global_user_settings.sampling_rate = SAMPLING_RATE_54K;
        else if(strcmp(sampling_rate_string, "80k") == 0) 
          global_user_settings.sampling_rate = SAMPLING_RATE_72K;
        else if(strcmp(sampling_rate_string, "90k") == 0) 
          global_user_settings.sampling_rate = SAMPLING_RATE_90K;
        else
          global_user_settings.sampling_rate = SAMPLING_RATE_36K;
      }
      else if (strcmp(entry, "scan.timing.simulation.enabled") == 0) {
        global_user_settings.rangefinder_mode = json_boolean_value(value);
        if(global_user_settings.rangefinder_mode)
        { 
          Module_Encoder_CaptureStop(); 
          Module_Motor_Enable(false);  
          Module_Encoder_SimulateStart();
        xTimerStop(motor_control_timer, portMAX_DELAY);
        xTimerStop(timer_control_timer, portMAX_DELAY);
        global_device_state.state_error |= MOTOR_ERROR;
        }    
        else
        { global_device_state.state_error &= ~MOTOR_ERROR;
      xTimerStart(motor_control_timer, portMAX_DELAY);
      xTimerStart(timer_control_timer, portMAX_DELAY);  
          Module_Encoder_CaptureStart(); 
          Module_Motor_Enable(true);  
          Module_Encoder_SimulateStop();
        }
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if(strcmp(entry, "read.encoder") == 0){
       global_user_settings.encoder_mode = json_boolean_value(value);
       json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "rangefinder.resolution")==0)
      {
        global_user_settings.rangefinder_resolution = json_integer_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "scan.angularOffset") == 0) {
        global_user_settings.zero_angle_offset = json_real_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "filters.shadowFilter.enabled") == 0) {
        global_user_settings.shadow_filter_enabled = json_boolean_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "filters.shadowFilter.strength") == 0) {
        global_user_settings.shadow_filter_strength = json_integer_value(value);
        Module_Filter_SetShadowFilterStrength(global_user_settings.shadow_filter_strength);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "filters.shadowFilter.minRange") == 0) {
        global_user_settings.shadow_filter_min_range = json_integer_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "filters.shadowFilter.maxRange") == 0) {
        global_user_settings.shadow_filter_max_range = json_integer_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }   
      else if (strcmp(entry, "transport.oob.autoStartStreaming") == 0) {
        global_user_settings.auto_start_streaming = json_boolean_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "transport.oob.targetAddress") == 0) {
        in_addr_t target_address = inet_addr(json_string_value(value));
        if (target_address == htonl(IPADDR_LOOPBACK) || target_address == IPADDR_ANY)
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        else {
          global_user_settings.oob_target_address = ntohl(target_address);
          json_object_set_new(response_object, "result", json_integer(0));
        }
      }
      else if (strcmp(entry, "transport.oob.targetPort") == 0) {
        global_user_settings.oob_target_port = json_integer_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "APD.voltageOffset") == 0  || strcmp(entry, "rangefinder.receiver.sensitivity.automatic.coeffs.constant") == 0)
      {
        global_user_settings.APD_voltage_offset = (int16_t)json_real_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "APD.voltageFactor") == 0 || strcmp(entry, "rangefinder.receiver.sensitivity.automatic.coeffs.linear") == 0)
      {
        global_user_settings.APD_voltage_factor = json_real_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "rangefinder.offset") == 0) {
        global_user_settings.rangefinder_offset = json_integer_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "rangefinder.intensityNormalizationHigherLimit") == 0) {
        global_user_settings.intensity_normalization_higher_limit = json_integer_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "rangefinder.normalization.intensity.scaleFactor1000x") == 0) {
        global_user_settings.intensity_factor = (float)(json_integer_value(value) / 1000.0 / 5000);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "rangefinder.highReflectFixedValue") == 0) {
        global_user_settings.high_reflect_fixed_value = json_integer_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "rangefinder.highReflectMinIntensity") == 0) {
        global_user_settings.high_reflect_min_intensity = json_integer_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "rangefinder.whiteReflectMaxIntensity") == 0) {
        global_user_settings.white_reflect_max_intensity = json_integer_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "rangefinder.averaging.enabled") == 0)
      {
        global_user_settings.average_filter_enabled = json_boolean_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      } 
      else if (strcmp(entry, "rangefinder.receiver.intensity.threshold") == 0) {
        global_user_settings.mask_intensity = json_integer_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "rangefinder.mask.enabled") == 0)
      {
        global_user_settings.mask_enable = json_boolean_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "rangefinder.mask.minAngle") == 0)
      {
        global_user_settings.mask_min_angle = json_real_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "rangefinder.mask.maxAngle") == 0)
      {
        global_user_settings.mask_max_angle = json_real_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "rangefinder.mask.region") == 0)
      {        
        int index = json_integer_value(json_object_get(params, "index"));
        if(index >= 0 && index < 4)
        {
          float start_angle = json_real_value(json_object_get(value, "start_angle"));
          float stop_angle = json_real_value(json_object_get(value, "stop_angle"));
          int mask_distance = json_integer_value(json_object_get(value, "distance"));
          if(start_angle >= 0 && start_angle <= 270)
            global_user_settings.mask_region[index].start_angle = start_angle;
          else
            return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
          if(stop_angle >= 0 && stop_angle <= 270)
            global_user_settings.mask_region[index].stop_angle = stop_angle;
          else
            return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
          if(mask_distance >= 0)
            global_user_settings.mask_region[index].mask_distance = mask_distance;
          else
            return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        }
        else
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;       
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "obstacleAvoidance.output.nonc") == 0)
      {
        global_user_settings.output_nonc = json_boolean_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "obstacleAvoidance.output.NpnOrPnp") == 0)
      {
        const char* npn_or_pnp = json_string_value(value);
        if(strcmp(npn_or_pnp, "NPN") == 0 || strcmp(npn_or_pnp, "npn") == 0)
          sprintf(global_user_settings.npn_or_pnp, "NPN");          
        else if(strcmp(npn_or_pnp, "PNP") == 0 || strcmp(npn_or_pnp, "pnp") == 0)
          sprintf(global_user_settings.npn_or_pnp, "PNP");
        else
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "obstacleAvoidance.detection.enabled") == 0)
      {
        global_user_settings.detection_enabled = json_boolean_value(value);
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "can.node.id") == 0) {
        int node_id = json_integer_value(value);
        if(node_id < 1)
          node_id = 1;
        else if(node_id > 127)
          node_id = 127;
        global_user_settings.node_id = node_id;
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "can.baudrate") == 0) {
        int baudrate = json_integer_value(value);
        if(baudrate == 125000 || baudrate == 250000 || baudrate == 500000 || baudrate == 1000000)
          global_user_settings.can_baudrate = baudrate;
        else 
          global_user_settings.can_baudrate = 1000000;
        
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "can.area.mode") == 0) {
        int mode = json_integer_value(value);
        if(mode == CAN_DECIDED || mode == AUTO_DECIDED)
          global_user_settings.area_mode = mode;
        else 
          global_user_settings.area_mode = CAN_DECIDED;
        
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "can.area.index") == 0) {
        int index = json_integer_value(value);
        if(index < 0)
          index = 0;
        else if(index > 63)
          index = 63;
        global_user_settings.area_index = index;
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "rangefinder.calibration.range.lookupTable") == 0) {
        int block = json_integer_value(json_object_get(params, "block"));
        if (block < 0 || block >= CALIBRATION_TABLE_BLOCK_COUNT)
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        if (!json_is_array(value) || json_array_size(value) != CALIBRATION_TABLE_BLOCK_SIZE)
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        
        int offset_base = block * CALIBRATION_TABLE_BLOCK_SIZE;
        for (int i = 0; i < CALIBRATION_TABLE_BLOCK_SIZE; i++) 
        {
          global_calibration_settings.calibration_table[i + offset_base] = json_integer_value(json_array_get(value, i));          
        }       
        json_object_set_new(response_object, "result", json_integer(0));      
      }
      else
        return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
    }
    else
      return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
  }
  else if (strcmp(method_name, "settings/persist") == 0) {
    if (Module_Settings_PersistUserSettings(&global_user_settings))
      json_object_set_new(response_object, "result", json_integer(0));
    else
      return LDCP_ERROR_JSON_RPC_INTERNAL_ERROR;
  }
  else if (strcmp(method_name, "calibration/get") == 0) {
    const char* entry = json_string_value(json_object_get(params, "entry"));
    if (entry) {
      if (strcmp(entry, "calibration.enabled") == 0)
        json_object_set_new(response_object, "result", json_boolean(global_calibration_settings.calibration_enabled));
      else if (strcmp(entry, "calibration.tables.lowPower") == 0) {
        int block = json_integer_value(json_object_get(params, "block"));
        if (block < 0 || block >= CALIBRATION_TABLE_BLOCK_COUNT)
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        else {
          static char encoded_items[BASE64_ENCODED_LENGTH(CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t)) + 1];
          int length = Util_Base64Encode(
            (uint8_t*)(global_calibration_settings.calibration_table + block * CALIBRATION_TABLE_BLOCK_SIZE),
            CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t), encoded_items, sizeof(encoded_items));
          encoded_items[length] = '\0';
          json_object_set_new(response_object, "result", json_string(encoded_items));
        }
      }
      else if (strcmp(entry, "calibration.tables.mediumPower") == 0) {
        int block = json_integer_value(json_object_get(params, "block"));
        if (block < 0 || block >= CALIBRATION_TABLE_BLOCK_COUNT)
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        else {
          static char encoded_items[BASE64_ENCODED_LENGTH(CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t)) + 1];
          int length = Util_Base64Encode(
            (uint8_t*)(global_calibration_settings.calibration_table + block * CALIBRATION_TABLE_BLOCK_SIZE),
            CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t), encoded_items, sizeof(encoded_items));
          encoded_items[length] = '\0';
          json_object_set_new(response_object, "result", json_string(encoded_items));
        }
      }
      else if (strcmp(entry, "calibration.tables.highPower") == 0) {
        int block = json_integer_value(json_object_get(params, "block"));
        if (block < 0 || block >= CALIBRATION_TABLE_BLOCK_COUNT)
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        else {
          static char encoded_items[BASE64_ENCODED_LENGTH(CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t)) + 1];
          int length = Util_Base64Encode(
            (uint8_t*)(global_calibration_settings.calibration_table + block * CALIBRATION_TABLE_BLOCK_SIZE),
            CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t), encoded_items, sizeof(encoded_items));
          encoded_items[length] = '\0';
          json_object_set_new(response_object, "result", json_string(encoded_items));
        }
      }
      else
        return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
    }
    else
      return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
  }
  else if (strcmp(method_name, "calibration/set") == 0) {
    const char* entry = json_string_value(json_object_get(params, "entry"));
    if (entry) {
      if (strcmp(entry, "calibration.enabled") == 0) {
        global_calibration_settings.calibration_enabled = json_boolean_value(json_object_get(params, "value"));
        json_object_set_new(response_object, "result", json_integer(0));
      }
      else if (strcmp(entry, "calibration.tables.lowPower") == 0) {
        int block = json_integer_value(json_object_get(params, "block"));
        const char* encoded_items = json_string_value(json_object_get(params, "items"));
        if (block < 0 || block >= CALIBRATION_TABLE_BLOCK_COUNT ||
          !encoded_items || strlen(encoded_items) != BASE64_ENCODED_LENGTH(CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t)))
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        static uint8_t decoded_items[BASE64_DECODED_LENGTH(BASE64_ENCODED_LENGTH(CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t)))];
        int count = Util_Base64Decode(encoded_items, strlen(encoded_items), decoded_items, sizeof(decoded_items));
        if (count == CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t)) {
          memcpy((uint8_t*)(global_calibration_settings.calibration_table + block * CALIBRATION_TABLE_BLOCK_SIZE),
            decoded_items, count);
          json_object_set_new(response_object, "result", json_integer(0));
        }
        else
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
      }
      else if (strcmp(entry, "calibration.tables.mediumPower") == 0) {
        int block = json_integer_value(json_object_get(params, "block"));
        const char* encoded_items = json_string_value(json_object_get(params, "items"));
        if (block < 0 || block >= CALIBRATION_TABLE_BLOCK_COUNT ||
          !encoded_items || strlen(encoded_items) != BASE64_ENCODED_LENGTH(CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t)))
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        static uint8_t decoded_items[BASE64_DECODED_LENGTH(BASE64_ENCODED_LENGTH(CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t)))];
        int count = Util_Base64Decode(encoded_items, strlen(encoded_items), decoded_items, sizeof(decoded_items));
        if (count == CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t)) {
          memcpy((uint8_t*)(global_calibration_settings.calibration_table + block * CALIBRATION_TABLE_BLOCK_SIZE),
            decoded_items, count);
          json_object_set_new(response_object, "result", json_integer(0));
        }
        else
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
      }
      else if (strcmp(entry, "calibration.tables.highPower") == 0) {
        int block = json_integer_value(json_object_get(params, "block"));
        const char* encoded_items = json_string_value(json_object_get(params, "items"));
        if (block < 0 || block >= CALIBRATION_TABLE_BLOCK_COUNT ||
          !encoded_items || strlen(encoded_items) != BASE64_ENCODED_LENGTH(CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t)))
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
        static uint8_t decoded_items[BASE64_DECODED_LENGTH(BASE64_ENCODED_LENGTH(CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t)))];
        int count = Util_Base64Decode(encoded_items, strlen(encoded_items), decoded_items, sizeof(decoded_items));
        if (count == CALIBRATION_TABLE_BLOCK_SIZE * sizeof(int16_t)) {
          memcpy((uint8_t*)(global_calibration_settings.calibration_table + block * CALIBRATION_TABLE_BLOCK_SIZE),
            decoded_items, count);
          json_object_set_new(response_object, "result", json_integer(0));
        }
        else
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
      }
      else if (strcmp(entry, "rangefinder.intensityThresholds.h2m") == 0) {
       
        json_object_set_new(response_object, "result", json_integer(0));
      }      
      else
        return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
    }
    else
      return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
  }
  else if (strcmp(method_name, "calibration/persist") == 0) {
    if (Module_Settings_PersistCalibrationSettings(&global_calibration_settings))
      json_object_set_new(response_object, "result", json_integer(0));
  }
  else if (strcmp(method_name, "areas/read") == 0) {
    const char* entry = json_string_value(json_object_get(params, "entry"));
    if (entry) {
      if (strcmp(entry, "obstacleAvoidance.area") == 0)
      {
        int index = json_integer_value(json_object_get(params, "index"));
        if(index < 0)
          index = 0;
        else if(index > 63)
          index = 63;
        Global_AreaSettings area_settings;
        area_settings.index = index;
        Module_Settings_LoadAreaSettings(&area_settings);
          
        static char encoded_items[BASE64_ENCODED_LENGTH(sizeof(Global_RegionStruct) * 3) + 1];
        int length = Util_Base64Encode((uint8_t*)(area_settings.region), sizeof(Global_RegionStruct) * 3, encoded_items, sizeof(encoded_items));
        encoded_items[length] = '\0';
        json_object_set_new(response_object, "result", json_string(encoded_items));
      } 
      else
        return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
    }
    else
      return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
  }
  else if (strcmp(method_name, "areas/write") == 0) {
    const char* entry = json_string_value(json_object_get(params, "entry"));
    if (entry) {
      if (strcmp(entry, "obstacleAvoidance.area") == 0)
      {
        int index = json_integer_value(json_object_get(params, "index"));
        if(index >= 0 && index < 64)
        {
          const char* encoded_items = json_string_value(json_object_get(params, "value"));
          Global_AreaSettings area_settings;
          area_settings.index = index;
          
          static uint8_t decoded_items[BASE64_DECODED_LENGTH(BASE64_ENCODED_LENGTH(sizeof(Global_RegionStruct) * 3))];
          int count = Util_Base64Decode(encoded_items, strlen(encoded_items), decoded_items, sizeof(decoded_items));
          if (count == sizeof(Global_RegionStruct) * 3) 
          {
            memcpy((uint8_t*)area_settings.region, decoded_items, count);
            if(Module_Settings_PersistAreaSettings(&area_settings))
            {
              if(global_area_settings.index == area_settings.index)
              {
                Module_Settings_LoadAreaSettings(&global_area_settings);
                Module_Detection_Init(&global_area_settings, &global_device_state);
              }
              json_object_set_new(response_object, "result", json_integer(0));
            }
            else
              return LDCP_ERROR_JSON_RPC_INTERNAL_ERROR;
          }
          else
            return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;          
        }                  
        else
          return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
      }    
      else
        return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
    }
    else
      return LDCP_ERROR_JSON_RPC_INVALID_PARAMS;
  }
  else if (strcmp(method_name, "areas/erase") == 0) {
    if (Module_Settings_EraseAreaSettings())
      json_object_set_new(response_object, "result", json_integer(0));
  }
  else
    return LDCP_ERROR_JSON_RPC_METHOD_NOT_FOUND;
  return LDCP_SUCCESS;
}

static const char* logic_ETH_GetErrorMessage(ldcp_error_t error_code)
{
  switch (error_code) {
  case LDCP_SUCCESS:
    return "Request completed successfully.";
  case LDCP_ERROR_INVALID_MESSAGE:
    return "Invalid request message format.";
  case LDCP_ERROR_CHECKSUM_MISMATCH:
    return "Checksum verification failed.";
  case LDCP_ERROR_JSON_RPC_PARSE_ERROR:
    return "Invalid JSON was received by the server.";
  case LDCP_ERROR_JSON_RPC_INVALID_REQUEST:
    return "The JSON sent is not a valid Request object.";
  case LDCP_ERROR_JSON_RPC_METHOD_NOT_FOUND:
    return "The method does not exist / is not available.";
  case LDCP_ERROR_JSON_RPC_INVALID_PARAMS:
    return "Invalid method parameter(s).";
  case LDCP_ERROR_JSON_RPC_INTERNAL_ERROR:
    return "Internal JSON-RPC error.";
  default:
    return "Unknown error.";
  }
}

static const char* logic_ETH_GetDeviceStateMessage(uint8_t error_code)
{
  static char error_string[100];
  memset(error_string, 0, 100);
  if(error_code & MOTOR_ERROR)
    sprintf(error_string, "Motor Error");    
  if(error_code & ENCODER_ERROR)
    sprintf(error_string + strlen(error_string), "/Encoder Error");    
  if(error_code & RANGE_ERROR)
    sprintf(error_string + strlen(error_string), "/Range Error"); 
  if(error_code & TDC_COMMUNICATION_ERROR)
    sprintf(error_string + strlen(error_string), "/TDC Communication Error"); 
  if(error_code & TDC_INTERRUPT_ERROR)
    sprintf(error_string + strlen(error_string), "/TDC Interrupt Error"); 
  if(strlen(error_string) == 0)
    sprintf(error_string, "OK");
  return (const char*)error_string;
}

static const char* logic_ETH_GetSampingRate(SamplingRateType sampling_rate)
{
  switch(sampling_rate)
  {
  case SAMPLING_RATE_18K:
    return "15k";
  case SAMPLING_RATE_36K:
    return "30k";
  case SAMPLING_RATE_54K:
    return "60k";
  case SAMPLING_RATE_72K:
    return "80k";
  case SAMPLING_RATE_90K:
    return "90k";
  default:
    return "error";    
  }
}
