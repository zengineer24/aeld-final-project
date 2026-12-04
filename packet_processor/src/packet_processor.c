#include <stdint.h>
#include <pthread.h>
#include <syslog.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <linux/nl80211.h>
#include <netlink/netlink.h>
#include <netlink/socket.h>
#include <netlink/genl/genl.h>
#include <netlink/genl/family.h>
#include <netlink/genl/ctrl.h>
#include <netlink/msg.h>
#include <netlink/attr.h>
#include <netlink/route/link.h>
#include <net/if.h>
#include <math.h>
#include <unistd.h>
#include "signal.h"
#include "circular-buffer.h"
#include "MQTTClient.h"

//General app defines
#define PCAP_ERRBUF_SIZE 1024
#define MAC_STRING_LENGTH_BYTES 18

//Define MQTT params
#define ADDRESS     "tcp://192.168.1.153:1883"
#define CLIENTID    "HAClient"
#define TOPIC       "RoomOccupied"
//#define PAYLOAD     "Hello World!"
#define QOS         1
#define TIMEOUT     10000L

#define MQTTPARAMS  "/etc/mqtt.conf"
#define IFNAME      "wlan0"
int keepRunning = 1;

typedef struct params
{
    struct aesd_circular_buffer* dataBufPtr;
    struct aesd_buffer_entry* newEntry;
    MQTTClient* haMQTT;
}threadParams;

//forward declaration of threads for use in main
void* packetReceiverThread(void* arg);
void* packetProcessorThread(void* arg);
int publishMQTT(MQTTClient* haClient, char* msg, int msgSize);

static int packetCallback(struct nl_msg *msg, void *arg);

void terminateHandler(int signum)
{
    keepRunning = 0;
}

/**
* This is the main function which calls the initialization, functional, and termination code.
*/
int main(int argc, char const *argv[])
{
    //declare variables
    struct sigaction terminateAction;
    pid_t daemonPid;
    struct sigevent sev;
    bool success = false;
    threadParams* td = malloc(sizeof(threadParams));
    pthread_t receiver, processor;
    MQTTClient client;
    char line[50];
    char user[50];
    char pass[50];
    int rc;

    //setup signals and make sure register is successful
    memset(&terminateAction, 0, sizeof(terminateAction));
    terminateAction.sa_handler = terminateHandler;

    //Setup sig handlers
    if(sigaction(SIGTERM, &terminateAction, NULL) != 0)
    {
        success = false;
        return success;
    }
    if(sigaction(SIGINT, &terminateAction, NULL) != 0)
    {
        success = false;
        return success;
    }

    //if -d flag asserted, start daemon
    if((argc == 2) && (strcmp(argv[1], "-d") == 0))
    {
        daemonPid = fork();
        if(daemonPid == -1)
        {
            return -1;
        } 
        else if(daemonPid != 0)
        {
            exit(EXIT_SUCCESS);
        }

        if(setsid() == -1)
        {
            return -1;
        }

        if(chdir("/") == -1)
        {
            return -1;
        }
    }

    //open user log to use with syslog for error reporting
    openlog(NULL, 0, LOG_USER);

    //Open file and read in MQTT params
    FILE* file = fopen(MQTTPARAMS, "r");
    if(file == NULL)
    {
        syslog(LOG_ERR, "Failed to open mqtt file");
        return 1;
    }

    //Read MQTT config data
    fgets(line, sizeof(line), file);
    for(int i = 0; i < sizeof(line); i++)
    {
        if((line[i] == '\n') || (line[i] == '\r')){
            line[i] = '\0';
            break;
        }
        if(line[i] == '\0')
        {
            break;
        }
    }
    memcpy(user, line, sizeof(user));
    fgets(line, sizeof(line), file);
    //Format for use with mqtt lib
    for(int i = 0; i < sizeof(line); i++)
    {
        if((line[i] == '\n') || (line[i] == '\r')){
            line[i] = '\0';
            break;
        }
        if(line[i] == '\0')
        {
            break;
        }
    }
    memcpy(pass, line, sizeof(pass));
    fclose(file);

    //Setup MQTT publisher
    MQTTClient_connectOptions conn_opts = MQTTClient_connectOptions_initializer;
 
    if ((rc = MQTTClient_create(&client, ADDRESS, CLIENTID,
        MQTTCLIENT_PERSISTENCE_NONE, NULL)) != MQTTCLIENT_SUCCESS)
    {
         syslog(LOG_ERR, "Failed to create client, return code %d\n", rc);
         exit(EXIT_FAILURE);
    }
 
    conn_opts.keepAliveInterval = 20;
    conn_opts.cleansession = 1;
    conn_opts.username = (const char*)&user;
    conn_opts.password = (const char*)&pass;
    if ((rc = MQTTClient_connect(client, &conn_opts)) != MQTTCLIENT_SUCCESS)
    {
        syslog(LOG_ERR, "Failed to connect, return code %d\n", rc);
    }

    //Setup buffer, since this should be shared among threads
    struct aesd_circular_buffer* packetBuffer = malloc(sizeof(struct aesd_circular_buffer));
    if(packetBuffer == NULL)
    {
        syslog(LOG_ERR, "Packet buffer is NULL");
    }

    struct aesd_buffer_entry* newEntry = malloc(sizeof(struct aesd_buffer_entry));
    if(newEntry == NULL)
    {
        syslog(LOG_ERR, "Entry is null");
    }
    memset(newEntry, 0, sizeof(struct aesd_buffer_entry));

    aesd_circular_buffer_init(packetBuffer);

    //init threadParams
    td->dataBufPtr = packetBuffer;
    td->newEntry = newEntry;
    td->haMQTT = &client;

    //Setup threads
    pthread_create(&receiver, NULL, packetReceiverThread, td);
    pthread_create(&processor, NULL, packetProcessorThread, td);


    //cleanup when program terminated
    pthread_join(receiver, NULL);
    pthread_join(processor, NULL);

    //Cleanup
    syslog(LOG_DEBUG, "Caught signal, exiting");

    closelog();

    free(packetBuffer);
    free(td);
    return 0;

}

void* packetReceiverThread(void* arg)
{
    //printf("Starting receiver thread\n");
    //Initial setup only needs to be done once
    //Setup socket
    struct nl_sock* packetSock = nl_socket_alloc();
    if(packetSock == NULL)
    {
        syslog(LOG_ERR, "Packet socket was null.\n");
        return NULL;
    }
    if(genl_connect(packetSock) != 0)
    {
        syslog(LOG_ERR, "Unable to connect to socket.\n");
        nl_socket_free(packetSock);
        return NULL;
    }

    int sockId = genl_ctrl_resolve(packetSock, "nl80211");
    if (sockId < 0) {
        syslog(LOG_ERR, "nl80211 not found.\n");
        nl_socket_free(packetSock);
        return NULL;
    }

    struct nl_cb* cb = nl_cb_alloc(NL_CB_CUSTOM);
    if(cb == NULL)
    {
        syslog(LOG_ERR, "Unable to allocated call-back");
        nl_socket_free(packetSock);
        return NULL;
    }

    if(nl_cb_set(cb, NL_CB_VALID, NL_CB_CUSTOM, packetCallback, arg) != 0)
    {
        syslog(LOG_ERR, "Unable to set callback function");
        nl_socket_free(packetSock);
        return NULL;
    }

    //printf("Made it to loop\n");
    struct nl_msg* msg;

    while(keepRunning)
    {
        //Generate and send request message
        msg = nlmsg_alloc();
        if(msg == NULL)
        {
            syslog(LOG_ERR, "Failed to allocate msg");
            nl_socket_free(packetSock);
            return NULL;
        }

        void* usrHdr = genlmsg_put(msg, NL_AUTO_PORT, NL_AUTO_SEQ, sockId, 0, NLM_F_DUMP, NL80211_CMD_GET_STATION, 0);
        if(usrHdr == NULL)
        {
            syslog(LOG_ERR, "Unable to populate message");
            nlmsg_free(msg);
            nl_socket_free(packetSock);
            return NULL;
        }

        int index = if_nametoindex(IFNAME);
        NLA_PUT_U32(msg, NL80211_ATTR_IFINDEX, index);

        if(nl_send_auto(packetSock, msg) < 0)
        {
            syslog(LOG_ERR, "Message send failed");
            nlmsg_free(msg);
            nl_socket_free(packetSock);
            return NULL;
        }

        //Receive response which triggers call-back function
        if(nl_recvmsgs(packetSock, cb) != 0)
        {
            syslog(LOG_ERR, "Message receive failed");
            nlmsg_free(msg);
            nl_socket_free(packetSock);
            return NULL;
        }

        nlmsg_free(msg);
        //sleep 150 ms between reads
        usleep(150000);
    }

    //If we get terminate signal and exit loop
    if(msg != NULL)
    {
        nlmsg_free(msg);
    }
    nl_socket_free(packetSock);
    //Good return
    return NULL;

    //Needed in case nla fails
    nla_put_failure:
        syslog(LOG_ERR, "Unable to build message!");
        return NULL;
}

void* packetProcessorThread(void* arg)
{
    //printf("Starting processor thread\n");
    threadParams* params = ((threadParams*)arg);
    double rollingMean = 0;
    uint64_t totalOperations = 0;

    // //Setup buffer, since this should be shared among threads
    // struct aesd_circular_buffer* dataBuffer = malloc(sizeof(struct aesd_circular_buffer));
    // if(dataBuffer == NULL)
    // {
    //     syslog(LOG_ERR, "Data buffer is NULL");
    // }

    // struct aesd_buffer_entry* addData = malloc(sizeof(struct aesd_buffer_entry));
    // if(addData == NULL)
    // {
    //     syslog(LOG_ERR, "Entry is null");
    // }
    // memset(addData, 0, sizeof(struct aesd_buffer_entry));

    // aesd_circular_buffer_init(dataBuffer);

    while(keepRunning)
    {
        //syslog(LOG_DEBUG, "Full: %d, New Data: %d\n", params->dataBufPtr->full, params->dataBufPtr->newData);
        //Wait for full buffer so sample size is sufficient
        if(params->dataBufPtr->full && params->dataBufPtr->newData)
        {
            //Copy to local buffer for processing so data isn't be overwritten at same time
            uint8_t index;
            int8_t localBuffer[AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED];
            AESD_CIRCULAR_BUFFER_FOREACH(params->dataBufPtr->out_offs, params->dataBufPtr, index, &localBuffer);

            // for(int i = 0; i < AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED; i++)
            // {
            //     syslog(LOG_DEBUG, "%d\n", localBuffer[i]);
            // }
        
            //Calculate variance between signal strengths
            double mean = 0;
            double variance = 0;
            for(int i = 0; i < AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED; i++)
            {
                mean += localBuffer[i];
            }
            mean = mean / AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED;
            // totalOperations += AES
            // rollingMean = rollingMean + (mean - rollingMean) * AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED / totalOperations;
            //sum of squares
            for(int j = 0; j < AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED; j++)
            {
                variance += ( (localBuffer[j] - mean) * (localBuffer[j] - mean) );
            }
            variance = variance / (AESDCHAR_MAX_WRITE_OPERATIONS_SUPPORTED - 1);
            variance = sqrt(variance);
            variance = exp(variance);
            //printf("Variance: %f\n", variance);

            char payload[20];
            //Send to HA via MQTT
            int len = sprintf(payload, "%.3f", variance);
            publishMQTT(params->haMQTT, payload, (len + 1));
        }
        //Reset so we can trigger again
        if(params->dataBufPtr->newData)
        {
            params->dataBufPtr->newData = false;
        }
        //sleep for a little until new data has been received
        usleep(150000);
    }
    //Disconnect and destroy on exit.
    if (MQTTClient_disconnect(*params->haMQTT, 10000) != MQTTCLIENT_SUCCESS)
        syslog(LOG_ERR, "Failed to disconnect\n");
    MQTTClient_destroy(*params->haMQTT);

}

static int packetCallback(struct nl_msg *msg, void *arg)
{
    //printf("Entering callback function\n");
    threadParams* params = ((threadParams*)arg);
    
    struct nlmsghdr* msgHdr = nlmsg_hdr(msg);
    if(msgHdr == NULL)
    {
        syslog(LOG_ERR, "Failed to parse msg header");
    }
    struct nlattr* msgAttr = nlmsg_find_attr(msgHdr, GENL_HDRLEN, NL80211_ATTR_STA_INFO);
    if(msgAttr == NULL)
    {
        syslog(LOG_ERR, "Failed to parse msg attr");
    }
    struct nlattr* dataAttr = nla_find(nla_data(msgAttr), nla_len(msgAttr), NL80211_STA_INFO_SIGNAL);
    if(dataAttr == NULL)
    {
        syslog(LOG_ERR, "Failed to parse data attr");
    }
    else
    {
        //Add data to buffer entry nad add to buffer
        int dataVal = nla_get_s8(dataAttr);
        int8_t* dataValPtr = malloc(sizeof(int8_t));
        *dataValPtr = dataVal;
        //printf("Data value: %d\n", dataVal);
        params->newEntry->dBmValPtr = dataValPtr;
        //printf("Value: %d\nAdding entry.\n", *params->newEntry->dBmValPtr);
        add_entry(params->dataBufPtr, params->newEntry);
        //syslog(LOG_DEBUG, "Added entry at in offset: %d successfully", (params->dataBufPtr->in_offs));
        params->newEntry->dBmValPtr = NULL;
    }
    return NL_OK;
}

int publishMQTT(MQTTClient* haClient, char* msg, int msgSize)
{
    MQTTClient_message pubmsg = MQTTClient_message_initializer;
    MQTTClient_deliveryToken token;
 
    pubmsg.payload = msg;
    pubmsg.payloadlen = msgSize;
    pubmsg.qos = QOS;
    pubmsg.retained = 0;

    int rc;

    if ((rc = MQTTClient_publishMessage(*haClient, TOPIC, &pubmsg, &token)) != MQTTCLIENT_SUCCESS)
    {
         syslog(LOG_ERR, "Failed to publish message, return code %d\n", rc);
    }

    // printf("Waiting for up to %d seconds for publication of %s\n"
    //         "on topic %s for client with ClientID: %s\n",
    //         (int)(TIMEOUT/1000), pubmsg.payload, TOPIC, CLIENTID);
    rc = MQTTClient_waitForCompletion(*haClient, token, TIMEOUT);

    //printf("Message with delivery token %d delivered\n", token);
    

    return rc;
}
