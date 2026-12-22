"""Presence transitions from ordinary detector messages; no model or motion calls."""
import math
import threading
import time
import uuid

DETECTIONS = 'r2r_msgs/msg/Detections2D'
BOOLEAN = 'std_msgs/msg/Bool'


class PresenceGate:
    """Debounced area occupancy. Silence is unknown, never evidence of departure."""
    def __init__(self, *, label='person', confidence=0.7, stable_ms=500,
                 release_ms=1500, cooldown_ms=30000, max_age_ms=2000):
        if not isinstance(label,str) or not label or len(label)>128:raise ValueError('invalid presence label')
        if type(confidence) not in (int,float) or not math.isfinite(confidence) or not 0<=confidence<=1:
            raise ValueError('invalid confidence threshold')
        for name,value,limit in [('stable_ms',stable_ms,60000),('release_ms',release_ms,60000),
                                 ('cooldown_ms',cooldown_ms,3600000),('max_age_ms',max_age_ms,60000)]:
            if type(value) is not int or not 0<=value<=limit or name=='max_age_ms' and value==0:
                raise ValueError('invalid '+name)
        self.label=label;self.confidence=confidence;self.stable_ms=stable_ms;self.release_ms=release_ms
        self.cooldown_ms=cooldown_ms;self.max_age_ms=max_age_ms;self.lock=threading.Lock()
        self.active=False;self.pending=None;self.since=0;self.last_received=None
        self.last_arrival=None;self.last_stamp=None;self.rejected=0;self.transitions=0

    def update(self,message, *, now_ms=None, monotonic_ms=None):
        now_ms=int(time.time()*1000) if now_ms is None else now_ms
        mono=int(time.monotonic()*1000) if monotonic_ms is None else monotonic_ms
        try:
            kind=getattr(message,'_type',None)
            stamp=now_ms;coordinates='';tracks=[]
            if kind==BOOLEAN:
                if type(message.data) is not bool:raise ValueError('invalid presence boolean')
                count=int(message.data)
            elif kind==DETECTIONS:
                header=message.header
                if type(header.stamp.sec) is not int or type(header.stamp.nanosec) is not int or not 0<=header.stamp.nanosec<1000000000:
                    raise ValueError('invalid detection timestamp')
                if not isinstance(header.frame_id,str) or len(header.frame_id)>256:
                    raise ValueError('invalid detection coordinate frame')
                source_ns=header.stamp.sec*1000000000+header.stamp.nanosec
                stamp=source_ns//1000000
                if stamp<=0 or not -1000<=now_ms-stamp<=self.max_age_ms:raise ValueError('stale detection')
                if len(message.detections)>1024:raise ValueError('too many detections')
                if any(not math.isfinite(d.confidence) or not 0<=d.confidence<=1 for d in message.detections):
                    raise ValueError('invalid detection confidence')
                matches=[d for d in message.detections if d.label==self.label and d.confidence>=self.confidence]
                count=len(matches);tracks=sorted({d.track_id for d in matches if d.track_id>=0})
                coordinates=header.frame_id
            else:raise ValueError('expected typed Detections2D or Bool')
            present=count>0
            with self.lock:
                if kind==DETECTIONS and self.last_stamp is not None and source_ns<=self.last_stamp:
                    raise ValueError('out-of-order detection')
                if self.last_received is not None and mono-self.last_received>self.max_age_ms:
                    self.pending=None
                self.last_received=mono
                if kind==DETECTIONS:self.last_stamp=source_ns
                if present==self.active:self.pending=None;return None
                if self.pending!=present:self.pending=present;self.since=mono
                duration=self.stable_ms if present else self.release_ms
                if mono-self.since<duration:return None
                if present and self.last_arrival is not None and mono-self.last_arrival<self.cooldown_ms:return None
                self.active=present;self.pending=None;self.transitions+=1
                if present:self.last_arrival=mono
                return {'event_id':uuid.uuid4().hex,'timestamp_ms':stamp,
                        'data':{'kind':'arrived' if present else 'departed','present':present,
                                'count':count,'track_ids':tracks,'observed_at_ms':stamp,
                                'message_type':kind,'coordinate_frame':coordinates}}
        except (ValueError,AttributeError,TypeError):
            with self.lock:self.rejected+=1
            return None

    def status(self):
        with self.lock:
            fresh=self.last_received is not None and int(time.monotonic()*1000)-self.last_received<=self.max_age_ms
            return {'state':('PRESENT' if self.active else 'ABSENT') if fresh else 'UNKNOWN',
                    'transitions':self.transitions,'rejected':self.rejected}
