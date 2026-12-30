// The UPnP descriptions. The service descriptions are generated from two small tables, because the
// XML itself is long and repetitive.
#include "app.h"
#include <stdlib.h>
#include <string.h>

typedef struct { const char *name, *args; } action_def;  // args: "<name>state variable", '>' in, '<' out
typedef struct { const char *name, *type, *extra; } var_def;

#define ID ">InstanceID=A_ARG_TYPE_InstanceID "

static const action_def avt_actions[] = {
    {"SetAVTransportURI", ID ">CurrentURI=AVTransportURI >CurrentURIMetaData=AVTransportURIMetaData"},
    {"SetNextAVTransportURI", ID ">NextURI=NextAVTransportURI >NextURIMetaData=NextAVTransportURIMetaData"},
    {"GetMediaInfo", ID "<NrTracks=NumberOfTracks <MediaDuration=CurrentMediaDuration <CurrentURI=AVTransportURI "
     "<CurrentURIMetaData=AVTransportURIMetaData <NextURI=NextAVTransportURI <NextURIMetaData=NextAVTransportURIMetaData "
     "<PlayMedium=PlaybackStorageMedium <RecordMedium=RecordStorageMedium <WriteStatus=RecordMediumWriteStatus"},
    {"GetTransportInfo", ID "<CurrentTransportState=TransportState <CurrentTransportStatus=TransportStatus <CurrentSpeed=TransportPlaySpeed"},
    {"GetPositionInfo", ID "<Track=CurrentTrack <TrackDuration=CurrentTrackDuration <TrackMetaData=CurrentTrackMetaData "
     "<TrackURI=CurrentTrackURI <RelTime=RelativeTimePosition <AbsTime=AbsoluteTimePosition "
     "<RelCount=RelativeCounterPosition <AbsCount=AbsoluteCounterPosition"},
    {"GetDeviceCapabilities", ID "<PlayMedia=PossiblePlaybackStorageMedia <RecMedia=PossibleRecordStorageMedia <RecQualityModes=PossibleRecordQualityModes"},
    {"GetTransportSettings", ID "<PlayMode=CurrentPlayMode <RecQualityMode=CurrentRecordQualityMode"},
    {"GetCurrentTransportActions", ID "<Actions=CurrentTransportActions"},
    {"Stop", ID},
    {"Play", ID ">Speed=TransportPlaySpeed"},
    {"Pause", ID},
    {"Seek", ID ">Unit=A_ARG_TYPE_SeekMode >Target=A_ARG_TYPE_SeekTarget"},
    {"Next", ID},
    {"Previous", ID},
    {0}};

static const var_def avt_vars[] = {
    {"TransportState", "string", "=STOPPED,PLAYING,TRANSITIONING,PAUSED_PLAYBACK,NO_MEDIA_PRESENT"},
    {"TransportStatus", "string", "=OK,ERROR_OCCURRED"},
    {"PlaybackStorageMedium", "string", "=NETWORK,NONE"}, {"RecordStorageMedium", "string", "=NOT_IMPLEMENTED"},
    {"PossiblePlaybackStorageMedia", "string", 0}, {"PossibleRecordStorageMedia", "string", 0},
    {"CurrentPlayMode", "string", "=NORMAL"}, {"TransportPlaySpeed", "string", "=1"},
    {"RecordMediumWriteStatus", "string", "=NOT_IMPLEMENTED"}, {"CurrentRecordQualityMode", "string", "=NOT_IMPLEMENTED"},
    {"PossibleRecordQualityModes", "string", 0}, {"NumberOfTracks", "ui4", "0-1"}, {"CurrentTrack", "ui4", "0-1"},
    {"CurrentTrackDuration", "string", 0}, {"CurrentMediaDuration", "string", 0}, {"CurrentTrackMetaData", "string", 0},
    {"CurrentTrackURI", "string", 0}, {"AVTransportURI", "string", 0}, {"AVTransportURIMetaData", "string", 0},
    {"NextAVTransportURI", "string", 0}, {"NextAVTransportURIMetaData", "string", 0},
    {"RelativeTimePosition", "string", 0}, {"AbsoluteTimePosition", "string", 0},
    {"RelativeCounterPosition", "i4", 0}, {"AbsoluteCounterPosition", "i4", 0}, {"CurrentTransportActions", "string", 0},
    {"LastChange", "string", "!"}, {"A_ARG_TYPE_SeekMode", "string", "=REL_TIME,ABS_TIME"},
    {"A_ARG_TYPE_SeekTarget", "string", 0}, {"A_ARG_TYPE_InstanceID", "ui4", 0}, {0}};

static const action_def rc_actions[] = {
    {"ListPresets", ID "<CurrentPresetNameList=PresetNameList"},
    {"SelectPreset", ID ">PresetName=A_ARG_TYPE_PresetName"},
    {"GetMute", ID ">Channel=A_ARG_TYPE_Channel <CurrentMute=Mute"},
    {"SetMute", ID ">Channel=A_ARG_TYPE_Channel >DesiredMute=Mute"},
    {"GetVolume", ID ">Channel=A_ARG_TYPE_Channel <CurrentVolume=Volume"},
    {"SetVolume", ID ">Channel=A_ARG_TYPE_Channel >DesiredVolume=Volume"},
    {0}};
static const var_def rc_vars[] = {
    {"PresetNameList", "string", 0}, {"Mute", "boolean", 0}, {"Volume", "ui2", "0-100"}, {"LastChange", "string", "!"},
    {"A_ARG_TYPE_Channel", "string", "=Master"}, {"A_ARG_TYPE_InstanceID", "ui4", 0},
    {"A_ARG_TYPE_PresetName", "string", "=FactoryDefaults"}, {0}};

static const action_def cm_actions[] = {
    {"GetProtocolInfo", "<Source=SourceProtocolInfo <Sink=SinkProtocolInfo"},
    {"GetCurrentConnectionIDs", "<ConnectionIDs=CurrentConnectionIDs"},
    {"GetCurrentConnectionInfo", ">ConnectionID=A_ARG_TYPE_ConnectionID <RcsID=A_ARG_TYPE_RcsID <AVTransportID=A_ARG_TYPE_AVTransportID "
     "<ProtocolInfo=A_ARG_TYPE_ProtocolInfo <PeerConnectionManager=A_ARG_TYPE_ConnectionManager "
     "<PeerConnectionID=A_ARG_TYPE_ConnectionID <Direction=A_ARG_TYPE_Direction <Status=A_ARG_TYPE_ConnectionStatus"},
    {0}};
static const var_def cm_vars[] = {
    {"SourceProtocolInfo", "string", 0}, {"SinkProtocolInfo", "string", 0}, {"CurrentConnectionIDs", "string", 0},
    {"A_ARG_TYPE_ConnectionStatus", "string", "=OK,Unknown"}, {"A_ARG_TYPE_ConnectionManager", "string", 0},
    {"A_ARG_TYPE_Direction", "string", "=Input,Output"}, {"A_ARG_TYPE_ProtocolInfo", "string", 0},
    {"A_ARG_TYPE_ConnectionID", "i4", 0}, {"A_ARG_TYPE_AVTransportID", "i4", 0}, {"A_ARG_TYPE_RcsID", "i4", 0}, {0}};

bool desc_scpd(const char *which, sbuf *b) {
    const action_def *ac;
    const var_def *va;
    if (!strcmp(which, "avt")) { ac = avt_actions; va = avt_vars; }
    else if (!strcmp(which, "rc")) { ac = rc_actions; va = rc_vars; }
    else if (!strcmp(which, "cm")) { ac = cm_actions; va = cm_vars; }
    else return false;
    sb_add(b, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"
              "<specVersion><major>1</major><minor>0</minor></specVersion><actionList>");
    for (; ac->name; ac++) {
        sb_fmt(b, "<action><name>%s</name><argumentList>", ac->name);
        for (const char *p = ac->args; *p;) {
            int n = (int)strcspn(p + 1, "="), v = (int)strcspn(p + n + 2, " ");
            sb_fmt(b, "<argument><name>%.*s</name><direction>%s</direction><relatedStateVariable>%.*s</relatedStateVariable></argument>",
                   n, p + 1, *p == '>' ? "in" : "out", v, p + n + 2);
            p += n + 2 + v;
            p += strspn(p, " ");
        }
        sb_add(b, "</argumentList></action>");
    }
    sb_add(b, "</actionList><serviceStateTable>");
    for (; va->name; va++) {
        const char *x = va->extra ? va->extra : "";
        sb_fmt(b, "<stateVariable sendEvents=\"%s\"><name>%s</name><dataType>%s</dataType>", *x == '!' ? "yes" : "no", va->name, va->type);
        if (*x == '=') {
            sb_add(b, "<allowedValueList>");
            for (x++; *x; x += *x == ',') {
                int n = (int)strcspn(x, ",");
                sb_fmt(b, "<allowedValue>%.*s</allowedValue>", n, x);
                x += n;
            }
            sb_add(b, "</allowedValueList>");
        } else if (*x && *x != '!') {
            sb_fmt(b, "<allowedValueRange><minimum>0</minimum><maximum>%s</maximum><step>1</step></allowedValueRange>", strchr(x, '-') + 1);
        }
        sb_add(b, "</stateVariable>");
    }
    sb_add(b, "</serviceStateTable></scpd>");
    return true;
}

void desc_device(app *a, sbuf *b) {
    static const struct { const char *type, *key; } sv[] = {{"AVTransport", "avt"}, {"RenderingControl", "rc"}, {"ConnectionManager", "cm"}};
    ts_config c;
    app_get_config(a, &c);
    sb_add(b, "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<root xmlns=\"urn:schemas-upnp-org:device-1-0\">"
              "<specVersion><major>1</major><minor>0</minor></specVersion><device>"
              "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType><friendlyName>");
    sb_xml(b, c.name);
    // Tempus changes its behaviour for some model names (Kodi), so this must stay a name of our own.
    sb_fmt(b, "</friendlyName><manufacturer>tempus-speaker</manufacturer><modelName>tempus-speaker</modelName>"
              "<modelNumber>%s</modelNumber><UDN>%s</UDN>"
              "<dlna:X_DLNADOC xmlns:dlna=\"urn:schemas-dlna-org:device-1-0\">DMR-1.50</dlna:X_DLNADOC>"
              "<presentationURL>/</presentationURL><serviceList>", a->version, a->udn);
    for (int i = 0; i < 3; i++)
        sb_fmt(b, "<service><serviceType>urn:schemas-upnp-org:service:%s:1</serviceType><serviceId>urn:upnp-org:serviceId:%s</serviceId>"
                  "<SCPDURL>/scpd/%s.xml</SCPDURL><controlURL>/ctl/%s</controlURL><eventSubURL>/evt/%s</eventSubURL></service>",
               sv[i].type, sv[i].type, sv[i].key, sv[i].key, sv[i].key);
    sb_add(b, "</serviceList></device></root>");
}
