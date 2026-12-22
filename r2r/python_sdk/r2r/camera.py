"""Continuous camera transport and bounded latest-frame observation adapters."""
import os
import hashlib
import json
import struct
from pathlib import Path
import re
import stat
import threading
import time
import uuid


class FrameStore:
    """Immutable, private frame files; live references are never evicted for space."""
    def __init__(self, root, camera_id, *, retention_ms=120000, max_files=128, max_bytes=134217728):
        if not isinstance(camera_id, str) or not re.fullmatch(r'[A-Za-z0-9_-]{1,80}', camera_id):
            raise ValueError('invalid camera_id')
        if not isinstance(root, str) or not Path(root).is_absolute() or Path(root) == Path('/'):
            raise ValueError('image_root must be an absolute restricted directory')
        if type(retention_ms) is not int or not 60000 <= retention_ms <= 3600000:
            raise ValueError('retention_ms must be 60000..3600000')
        if type(max_files) is not int or not 1 <= max_files <= 4096:
            raise ValueError('max_files must be 1..4096')
        if type(max_bytes) is not int or not 8388608 <= max_bytes <= 1073741824:
            raise ValueError('max_bytes must be 8 MiB..1 GiB')
        self.root=Path(root);self.root.mkdir(parents=True,exist_ok=True,mode=0o700)
        self.directory=self.root/camera_id
        self.directory.mkdir(mode=0o700,exist_ok=True)
        info=self.directory.lstat()
        if not stat.S_ISDIR(info.st_mode) or info.st_uid!=os.geteuid() or info.st_mode&0o077:
            raise ValueError('camera frame directory must be owner-only')
        self.camera_id=camera_id;self.retention_ms=retention_ms;self.max_files=max_files;self.max_bytes=max_bytes
        self.lock=threading.Lock()
        self.fd=os.open(str(self.directory),os.O_RDONLY|os.O_DIRECTORY|os.O_NOFOLLOW)
        import fcntl
        self.lock_fd=os.open('.lock',os.O_CREAT|os.O_RDWR|os.O_NOFOLLOW,0o600,dir_fd=self.fd)
        try:fcntl.flock(self.lock_fd,fcntl.LOCK_EX|fcntl.LOCK_NB)
        except OSError:
            self.close();raise ValueError('camera_id is already owned by another snapshot service')

    def save(self, jpeg, observed_at_ms, width, height):
        if not isinstance(jpeg,bytes) or len(jpeg)>8388608:
            raise ValueError('camera image must be at most 8 MiB')
        if jpeg.startswith(b'\xff\xd8\xff'):extension='jpg';mime='image/jpeg'
        elif jpeg.startswith(b'\x89PNG\r\n\x1a\n'):extension='png';mime='image/png'
        else:raise ValueError('camera image must be JPEG or PNG')
        now=int(time.time()*1000)
        if type(observed_at_ms) is not int or not -1000<=now-observed_at_ms<=60000:
            raise ValueError('camera frame timestamp missing or stale')
        with self.lock:
            count=0;size=0
            for name in os.listdir(self.fd):
                if not re.fullmatch(r'[0-9a-f]{32}\.(jpg|png)',name):continue
                info=os.stat(name,dir_fd=self.fd,follow_symlinks=False)
                if not stat.S_ISREG(info.st_mode):raise ValueError('invalid frame cache entry')
                if now-int(info.st_mtime*1000)>self.retention_ms:
                    os.unlink(name,dir_fd=self.fd)
                else:count+=1;size+=info.st_size
            if count>=self.max_files or size+len(jpeg)>self.max_bytes:
                raise ValueError('camera frame cache full; unexpired evidence retained')
            name=uuid.uuid4().hex+'.'+extension
            fd=os.open(name,os.O_WRONLY|os.O_CREAT|os.O_EXCL|os.O_NOFOLLOW,0o600,dir_fd=self.fd)
            try:
                with os.fdopen(fd,'wb') as stream:stream.write(jpeg)
            except Exception:
                os.unlink(name,dir_fd=self.fd);raise
        return {'image_ref':self.camera_id+'/'+name,'observed_at_ms':observed_at_ms,
                'camera_id':self.camera_id,'mime_type':mime,'width':width,'height':height}

    def close(self):
        for field in ('lock_fd','fd'):
            fd=getattr(self,field,None)
            if fd is not None:os.close(fd);setattr(self,field,None)


class SnapshotCamera:
    """Capture is active only while this explicitly configured service is resident."""
    def __init__(self, *, device=0, image_root=None, camera_id='camera', frame_id='', fps=5, max_age_ms=2000,
                 wait_timeout_ms=3000, max_width=1280, jpeg_quality=85, retention_ms=120000,
                 max_files=128, max_bytes=134217728):
        if type(device) is not int or device<0:raise ValueError('device must be a nonnegative local camera index')
        for name,value,lo,hi in [('fps',fps,1,30),('max_age_ms',max_age_ms,1,60000),
                ('wait_timeout_ms',wait_timeout_ms,1,5000),('max_width',max_width,64,4096),
                ('jpeg_quality',jpeg_quality,1,100)]:
            if type(value) is not int or not lo<=value<=hi:raise ValueError('invalid '+name)
        if not isinstance(camera_id,str) or not re.fullmatch(r'[A-Za-z0-9_-]{1,80}',camera_id):
            raise ValueError('invalid camera_id')
        import cv2
        self.cv=cv2;self.device=device;self.max_age_ms=max_age_ms;self.wait_timeout_ms=wait_timeout_ms
        self.max_width=max_width;self.jpeg_quality=jpeg_quality;self.period=1/fps
        self.store=FrameStore(image_root,camera_id,retention_ms=retention_ms,max_files=max_files,max_bytes=max_bytes) if image_root else None
        self.camera_id=camera_id;self.coordinate_frame=frame_id or camera_id+'_optical';self.epoch=uuid.uuid4().hex;self.sequence=0
        self.condition=threading.Condition();self.stopped=threading.Event();self.latest=None
        self.thread=threading.Thread(target=self._capture,name='r2r-camera-'+camera_id,daemon=True)
        self.thread.start()

    def _capture(self):
        capture=None
        try:
            capture=self.cv.VideoCapture(self.device)
            capture.set(self.cv.CAP_PROP_BUFFERSIZE,1)
            if not capture.isOpened():return
            while not self.stopped.is_set():
                # Continuously drain the driver queue; retain only one frame in application memory.
                ok,frame=capture.read()
                stamp=int(time.time()*1000);monotonic=time.monotonic()
                if ok and frame is not None:
                    with self.condition:
                        if self.latest is None or monotonic-self.latest[2]>=self.period:
                            self.sequence+=1
                            self.latest=(frame,stamp,monotonic,self.sequence);self.condition.notify_all()
                else:self.stopped.wait(.05)
        finally:
            if capture is not None:capture.release()
            self.stopped.set()
            with self.condition:self.condition.notify_all()

    def encoded_frame(self, after_sequence=None):
        end=time.monotonic()+self.wait_timeout_ms/1000
        with self.condition:
            while True:
                if self.stopped.is_set():raise ValueError('camera unavailable')
                if (self.latest and (time.monotonic()-self.latest[2])*1000<=self.max_age_ms
                        and (after_sequence is None or self.latest[3]>after_sequence)):
                    frame,stamp,_,sequence=self.latest;frame=frame.copy();break
                remaining=end-time.monotonic()
                if remaining<=0:raise ValueError('fresh camera frame unavailable')
                self.condition.wait(remaining)
        height,width=frame.shape[:2]
        if width>self.max_width:
            frame=self.cv.resize(frame,(self.max_width,max(1,height*self.max_width//width)))
            height,width=frame.shape[:2]
        ok,encoded=self.cv.imencode('.jpg',frame,[self.cv.IMWRITE_JPEG_QUALITY,self.jpeg_quality])
        if not ok:raise ValueError('camera JPEG encoding failed')
        image=encoded.tobytes()
        metadata={'schema_version':'r2r.camera_frame.v1','source_id':self.camera_id,
                  'stream_epoch':self.epoch,'frame_id':str(sequence),
                  'captured_at_unix_ms':stamp,'width':width,'height':height,
                  'mime_type':'image/jpeg','coordinate_frame':self.coordinate_frame}
        return image,metadata

    def snapshot(self):
        if self.store is None:raise ValueError('snapshot requires image_root')
        image,metadata=self.encoded_frame()
        metadata=dict(metadata,image_sha256=hashlib.sha256(image).hexdigest())
        return persist_frame(self.store,image,metadata)

    def close(self):
        self.stopped.set()
        with self.condition:self.condition.notify_all()
        self.thread.join(timeout=1)
        if self.store:self.store.close()
        if self.thread.is_alive():raise RuntimeError('camera capture did not stop; worker must not be reused')


MAX_FRAME_BYTES=8388608
MAX_HEADER_BYTES=16384


def camera_topic(session_id, camera_id):
    """Scope a continuous camera feed to its owning Task session."""
    if not isinstance(session_id,str) or not re.fullmatch(r'[A-Za-z0-9_-]{1,128}',session_id):
        raise ValueError('invalid camera session')
    if not isinstance(camera_id,str) or not re.fullmatch(r'[A-Za-z0-9_-]{1,80}',camera_id):
        raise ValueError('invalid camera_id')
    return 'camera/'+session_id+'/'+camera_id+'/frames'


def encode_camera_frame(image, metadata):
    """Legacy wire adapter: header length, JSON metadata, then encoded image."""
    if not isinstance(image,bytes) or not 1<=len(image)<=MAX_FRAME_BYTES:
        raise ValueError('invalid camera image size')
    header=json.dumps(metadata,separators=(',',':'),allow_nan=False).encode()
    if not 1<=len(header)<=MAX_HEADER_BYTES:raise ValueError('invalid camera header size')
    return struct.pack('>I',len(header))+header+image


COMPRESSED_IMAGE = 'sensor_msgs/msg/CompressedImage'
RAW_IMAGE = 'sensor_msgs/msg/Image'


def camera_message(image, metadata):
    """Publish ordinary image data; arbitration identity is not part of the message."""
    from .msg import message_class
    stamp=metadata['captured_at_unix_ms']
    return message_class(COMPRESSED_IMAGE)(
        header={'stamp':{'sec':stamp//1000,'nanosec':(stamp%1000)*1000000},
                'frame_id':metadata.get('coordinate_frame',metadata['source_id'])},
        format='png' if image.startswith(b'\x89PNG\r\n\x1a\n') else 'jpeg',data=image)


def image_metadata(message):
    kind=getattr(message,'_type',None)
    if kind not in (COMPRESSED_IMAGE,RAW_IMAGE):raise ValueError('expected a typed Image or CompressedImage')
    stamp=message.header.stamp
    if type(stamp.sec) is not int or type(stamp.nanosec) is not int or not 0<=stamp.nanosec<1000000000:
        raise ValueError('invalid image timestamp')
    ns=stamp.sec*1000000000+stamp.nanosec
    if ns<=0:raise ValueError('image acquisition timestamp is required')
    if not isinstance(message.header.frame_id,str) or len(message.header.frame_id)>256:
        raise ValueError('invalid image coordinate frame')
    if not isinstance(message.data,(bytes,bytearray,memoryview)) or not 0<len(message.data)<=MAX_FRAME_BYTES:
        raise ValueError('image payload exceeds byte budget')
    if kind==COMPRESSED_IMAGE and (not isinstance(message.format,str) or len(message.format)>256):
        raise ValueError('invalid compressed image format')
    if kind==RAW_IMAGE:
        channels={'rgb8':3,'bgr8':3,'mono8':1,'rgba8':4,'bgra8':4}.get(message.encoding)
        if not channels or not 1<=message.width<=16384 or not 1<=message.height<=16384:
            raise ValueError('unsupported raw image encoding or dimensions')
        if message.step<message.width*channels or message.step*message.height!=len(message.data):
            raise ValueError('raw image stride or payload size mismatch')
    metadata={'message_type':kind,'coordinate_frame':message.header.frame_id,
              'source_stamp_ns':ns,'captured_at_unix_ms':ns//1000000}
    if kind==RAW_IMAGE:metadata.update(width=message.width,height=message.height)
    return metadata


def decode_image_message(message):
    metadata=image_metadata(message)
    if message._type==COMPRESSED_IMAGE:
        image=bytes(message.data)
        if not (image.startswith(b'\xff\xd8\xff') or image.startswith(b'\x89PNG\r\n\x1a\n')):
            raise ValueError('only JPEG and PNG compressed images are supported')
        format_name=message.format.lower()
        if format_name and not any(codec in format_name for codec in ('jpeg','jpg','png')):
            raise ValueError('unsupported compressed image codec')
        if ('png' in format_name and not image.startswith(b'\x89PNG')) or (any(codec in format_name for codec in ('jpeg','jpg')) and not image.startswith(b'\xff\xd8')):
            raise ValueError('compressed image format and bytes differ')
    else:
        import cv2
        import numpy as np
        channels={'rgb8':3,'bgr8':3,'mono8':1,'rgba8':4,'bgra8':4}[message.encoding]
        pixels=np.frombuffer(message.data,dtype=np.uint8).reshape(message.height,message.step)
        pixels=pixels[:,:message.width*channels].reshape(message.height,message.width,channels)
        if message.encoding=='rgb8':pixels=cv2.cvtColor(pixels,cv2.COLOR_RGB2BGR)
        elif message.encoding=='rgba8':pixels=cv2.cvtColor(pixels,cv2.COLOR_RGBA2BGR)
        elif message.encoding=='bgra8':pixels=cv2.cvtColor(pixels,cv2.COLOR_BGRA2BGR)
        elif channels==1:pixels=pixels[:,:,0]
        ok,encoded=cv2.imencode('.jpg',pixels,[cv2.IMWRITE_JPEG_QUALITY,85])
        if not ok:raise ValueError('raw image encoding failed')
        image=encoded.tobytes()
    metadata['image_sha256']=hashlib.sha256(image).hexdigest()
    return image,metadata


def decode_camera_frame(payload):
    if getattr(payload,'_type',None) in (COMPRESSED_IMAGE,RAW_IMAGE):
        return decode_image_message(payload)
    if not isinstance(payload,(bytes,bytearray)) or not 5<=len(payload)<=MAX_FRAME_BYTES+MAX_HEADER_BYTES+4:
        raise ValueError('invalid camera frame size')
    size=struct.unpack('>I',payload[:4])[0]
    if not 1<=size<=MAX_HEADER_BYTES or size+4>=len(payload):raise ValueError('invalid camera header size')
    from .model_arbitration import strict_json
    metadata=strict_json(payload[4:4+size])
    if not isinstance(metadata,dict) or metadata.get('schema_version')!='r2r.camera_frame.v1':
        raise ValueError('unsupported camera frame version')
    for key in ('source_id','stream_epoch','frame_id'):
        if not isinstance(metadata.get(key),str) or not 1<=len(metadata[key])<=128:
            raise ValueError('camera frame identity required')
    if not re.fullmatch(r'[0-9]{1,20}',metadata['frame_id']):raise ValueError('camera frame_id must be an unsigned sequence')
    stamp=metadata.get('captured_at_unix_ms')
    if type(stamp) is not int or stamp<=0:raise ValueError('camera timestamp required')
    for key in ('width','height'):
        if key in metadata and (type(metadata[key]) is not int or not 1<=metadata[key]<=65536):
            raise ValueError('invalid camera dimensions')
    image=bytes(payload[4+size:])
    if len(image)>MAX_FRAME_BYTES or not (image.startswith(b'\xff\xd8\xff') or image.startswith(b'\x89PNG\r\n\x1a\n')):
        raise ValueError('camera frame must contain JPEG or PNG')
    if metadata.get('image_sha256')!=hashlib.sha256(image).hexdigest():
        raise ValueError('camera image hash mismatch')
    return image,metadata


def persist_frame(store,image,metadata):
    result=store.save(image,metadata['captured_at_unix_ms'],metadata.get('width'),metadata.get('height'))
    for key in ('source_id','stream_epoch','frame_id','image_sha256','sample_id',
                'message_type','coordinate_frame','source_stamp_ns'):
        if key in metadata:result[key]=metadata[key]
    return result


class StreamObservation:
    """One latest compressed frame in memory; only requested evidence is persisted."""
    def __init__(self, image_root, camera_id='camera', max_age_ms=2000, wait_timeout_ms=3000,
                 retention_ms=120000, max_files=128, max_bytes=134217728):
        for key,value,maximum in [('max_age_ms',max_age_ms,60000),('wait_timeout_ms',wait_timeout_ms,5000)]:
            if type(value) is not int or not 1<=value<=maximum:raise ValueError('invalid '+key)
        self.store=FrameStore(image_root,camera_id,retention_ms=retention_ms,max_files=max_files,max_bytes=max_bytes)
        self.camera_id=camera_id;self.max_age_ms=max_age_ms;self.wait_timeout_ms=wait_timeout_ms
        self.condition=threading.Condition();self.latest=None;self.closed=False
        self.received=0;self.rejected=0;self.epochs=[]

    def receive(self,payload):
        try:
            typed=getattr(payload,'_type',None) in (COMPRESSED_IMAGE,RAW_IMAGE)
            if typed:
                meta=image_metadata(payload)
                # No JPEG conversion, file write or model request in the stream callback.
                image=payload
            else:
                image,meta=decode_camera_frame(payload)
                if meta['source_id']!=self.camera_id:raise ValueError('unexpected camera source')
            age=int(time.time()*1000)-meta['captured_at_unix_ms']
            if not -1000<=age<=self.max_age_ms:raise ValueError('camera frame expired or clock mismatch')
            with self.condition:
                if self.closed:return
                if self.latest:
                    previous=self.latest[1]
                    if typed and 'source_stamp_ns' in previous:
                        if meta['source_stamp_ns']<=previous['source_stamp_ns']:raise ValueError('duplicate or out-of-order image')
                    elif not typed:
                        epoch=meta['stream_epoch']
                        if epoch==previous.get('stream_epoch'):
                            if int(meta['frame_id'])<=int(previous['frame_id']):raise ValueError('out-of-order camera frame')
                        elif epoch in self.epochs:raise ValueError('retired camera epoch')
                if not typed and meta['stream_epoch'] not in self.epochs:
                    self.epochs.append(meta['stream_epoch']);self.epochs=self.epochs[-16:]
                if typed:meta.update(source_id=self.camera_id)
                self.latest=(image,meta,time.monotonic());self.received+=1;self.condition.notify_all()
        except (ValueError,TypeError,UnicodeError,struct.error,AttributeError):
            with self.condition:self.rejected+=1

    def snapshot(self):
        end=time.monotonic()+self.wait_timeout_ms/1000
        with self.condition:
            while True:
                if self.closed:raise ValueError('camera observation closed')
                if self.latest:
                    image,meta,received=self.latest
                    age=int(time.time()*1000)-meta['captured_at_unix_ms']
                    if -1000<=age<=self.max_age_ms and (time.monotonic()-received)*1000<=self.max_age_ms:
                        if 'source_stamp_ns' in meta and 'sample_id' not in meta:
                            meta['sample_id']=uuid.uuid4().hex
                        meta=dict(meta)
                        break
                remaining=end-time.monotonic()
                if remaining<=0:raise ValueError('fresh camera stream frame unavailable')
                self.condition.wait(remaining)
        if getattr(image,'_type',None) in (COMPRESSED_IMAGE,RAW_IMAGE):
            image,decoded=decode_image_message(image)
            meta=dict(meta,**decoded)
        return persist_frame(self.store,image,meta)

    def close(self):
        with self.condition:
            self.closed=True;self.latest=None;self.condition.notify_all();self.store.close()


class CameraBroadcast:
    """Encode/publish the latest capture at camera fps, without an output file queue."""
    def __init__(self,camera,publish):
        self.camera=camera;self.publish=publish;self.stop=threading.Event();self.lock=threading.Lock()
        self.published=0;self.dropped=0;self.last_frame=None;self.error=None
        self.thread=threading.Thread(target=self._run,name='r2r-camera-broadcast',daemon=True)
        self.thread.start()

    def _run(self):
        sequence=None
        while not self.stop.is_set():
            try:
                image,meta=self.camera.encoded_frame(sequence);sequence=int(meta['frame_id'])
                if self.stop.is_set():break
                ok=self.publish(camera_message(image,meta))
                with self.lock:
                    if ok:self.published+=1
                    else:self.dropped+=1
                    self.last_frame=meta;self.error=None
            except Exception:
                if self.stop.is_set():break
                with self.lock:self.error='camera_stream_unavailable'
                self.stop.wait(.1)

    def status(self):
        with self.lock:
            return {'published':self.published,'dropped':self.dropped,'error':self.error,
                    'frame':dict(self.last_frame) if self.last_frame else None}

    def close(self):
        self.stop.set()
        try:self.camera.close()
        finally:self.thread.join(timeout=2)
        if self.thread.is_alive():raise RuntimeError('camera publisher did not stop; worker must not be reused')
