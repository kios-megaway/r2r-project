"""Load deployment-approved image references for multimodal model requests."""
import base64
import os
import stat
from pathlib import Path
import time


def image_parts(context, profile):
    refs=[]
    def visit(value):
        if isinstance(value,dict):
            if 'image_ref' in value: refs.append(value)
            else:
                for item in value.values():visit(item)
        elif isinstance(value,list):
            for item in value:visit(item)
    visit(context.get('inputs',{}))
    for evidence in context.get('evidence',[]):
        if evidence.get('success') and evidence.get('fresh'):visit(evidence.get('data',{}))
    if not refs:return []
    root=profile.get('image_root')
    if not root:raise ValueError('image references require a configured image_root')
    root=Path(root).resolve(strict=True)
    if not root.is_dir() or root==Path('/'):raise ValueError('image_root must be a restricted directory')
    if len(refs)>4:raise ValueError('at most four model images per request')
    parts=[];total=0;now=int(time.time()*1000)
    for ref in refs:
        name=ref['image_ref'];stamp=ref.get('observed_at_ms')
        if not isinstance(name,str) or Path(name).is_absolute():raise ValueError('image_ref must be a relative path')
        components=Path(name).parts
        if not components or any(part in ('.','..') for part in components):raise ValueError('image reference outside image_root')
        if type(stamp) is not int or not -1000<=now-stamp<=profile.get('max_image_age_ms',5000):
            raise ValueError('image timestamp missing or stale')
        limit=profile.get('max_image_bytes',4*1024*1024)
        directory=os.open(str(root),os.O_RDONLY|os.O_DIRECTORY|os.O_NOFOLLOW)
        try:
            for part in components[:-1]:
                child=os.open(part,os.O_RDONLY|os.O_DIRECTORY|os.O_NOFOLLOW,dir_fd=directory)
                os.close(directory);directory=child
            fd=os.open(components[-1],os.O_RDONLY|os.O_NOFOLLOW|os.O_NONBLOCK,dir_fd=directory)
            with os.fdopen(fd,'rb') as stream:
                if not stat.S_ISREG(os.fstat(stream.fileno()).st_mode):raise ValueError('image must be a regular file')
                raw=stream.read(limit+1)
        finally:os.close(directory)
        total+=len(raw)
        if total>limit:raise ValueError('model images exceed byte budget')
        if raw.startswith(b'\x89PNG\r\n\x1a\n'):mime='image/png'
        elif raw.startswith(b'\xff\xd8\xff'):mime='image/jpeg'
        elif raw.startswith(b'RIFF') and raw[8:12]==b'WEBP':mime='image/webp'
        else:raise ValueError('unsupported image signature')
        parts.append({'type':'image_url','image_url':{'url':'data:'+mime+';base64,'+base64.b64encode(raw).decode('ascii')}})
    return parts
