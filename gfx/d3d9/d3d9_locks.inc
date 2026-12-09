struct ResourceLock {void* native;uint32_t guest,size,pitch,rowBytes,rows,flags;CompressedView compressed{};RECT rectangle{};uint32_t nativePitch{};uint32_t slicePitch{},depth{1};bool buffer{false},shadow{false};uint32_t bufferOffset{0};};
std::map<uint64_t,ResourceLock> resourceLocks;
uint64_t lockKey(uint32_t object,uint32_t subresource){return (uint64_t(object)<<32)|subresource;}
uint32_t rowBytes(D3DFORMAT format,uint32_t width){
    switch(format){
    case D3DFMT_DXT1:return ((width+3)/4)*8;
    case D3DFMT_DXT2:case D3DFMT_DXT3:case D3DFMT_DXT4:case D3DFMT_DXT5:return ((width+3)/4)*16;
    case D3DFMT_R8G8B8:return width*3;
    case D3DFMT_A8:case D3DFMT_L8:case D3DFMT_P8:return width;
    case D3DFMT_R5G6B5:case D3DFMT_X1R5G5B5:case D3DFMT_A1R5G5B5:case D3DFMT_A4R4G4B4:
    case D3DFMT_X4R4G4B4:case D3DFMT_A8L8:case D3DFMT_L16:case D3DFMT_R16F:case D3DFMT_V8U8:return width*2;
    case D3DFMT_A8R8G8B8:case D3DFMT_X8R8G8B8:case D3DFMT_A8B8G8R8:case D3DFMT_X8B8G8R8:
    case D3DFMT_A2R10G10B10:case D3DFMT_A2B10G10R10:case D3DFMT_G16R16:case D3DFMT_R32F:
    case D3DFMT_G16R16F:case D3DFMT_Q8W8V8U8:case D3DFMT_V16U16:return width*4;
    case D3DFMT_A16B16G16R16:case D3DFMT_A16B16G16R16F:case D3DFMT_G32R32F:return width*8;
    case D3DFMT_A32B32G32R32F:return width*16;
    default:throw std::runtime_error("D3D9 lock pixel format pending: "+std::to_string(format));
    }
}
bool blockCompressed(D3DFORMAT format){return format>=D3DFMT_DXT1&&format<=D3DFMT_DXT5;}
HRESULT lockPixels(uint32_t address,uint32_t subresource,const D3DSURFACE_DESC& desc,
                   const D3DLOCKED_RECT& native,const RECT* rect,uint32_t flags,uint32_t output){
    uint32_t width=rect?rect->right-rect->left:desc.Width,height=rect?rect->bottom-rect->top:desc.Height;
    auto view=compressionView(address);
    if(view.texture){
        if(subresource){view.level=subresource%32;view.face=subresource/32;}
        auto& texture=*view.texture;uint32_t fullWidth=texture.mipWidth(view.level),fullHeight=texture.mipHeight(view.level);
        RECT region=rect?*rect:RECT{0,0,static_cast<LONG>(fullWidth),static_cast<LONG>(fullHeight)};
        if(region.left<0||region.top<0||region.right>static_cast<LONG>(fullWidth)||region.bottom>static_cast<LONG>(fullHeight)||region.right<=region.left||region.bottom<=region.top)
            throw std::runtime_error("Invalid compressed lock rectangle");
        if((region.left%4)||(region.top%4)||(region.right%4&&region.right!=static_cast<LONG>(fullWidth))||(region.bottom%4&&region.bottom!=static_cast<LONG>(fullHeight)))
            throw std::runtime_error("Compressed lock rectangle must follow block boundaries");
        if(native.Pitch<=0||static_cast<uint32_t>(native.Pitch)<static_cast<uint32_t>(region.right-region.left)*4)throw std::runtime_error("Invalid decoded texture pitch");
        uint32_t pitch=texture.pitch(view.level),rows=(region.bottom-region.top+3)/4,bytes=((region.right-region.left+3)/4)*texture.blockBytes();
        uint32_t temporary=allocateGuest(pitch*rows),offset=(region.top/4)*pitch+(region.left/4)*texture.blockBytes();auto& raw=texture.bytes(view.face,view.level);
        if(!(flags&D3DLOCK_DISCARD))for(uint32_t row=0;row<rows;++row)std::memcpy(static_cast<uint8_t*>(pointer(temporary))+row*pitch,raw.data()+offset+row*pitch,bytes);
        resourceLocks.emplace(lockKey(address,subresource),ResourceLock{native.pBits,temporary,pitch*rows,pitch,bytes,rows,flags,view,region,static_cast<uint32_t>(native.Pitch)});
        write(output,pitch);write(output+4,temporary);return D3D_OK;
    }
    uint32_t rows=blockCompressed(desc.Format)?(height+3)/4:height,bytes=rowBytes(desc.Format,width);
    if(native.Pitch<=0||static_cast<uint32_t>(native.Pitch)<bytes||!rows)throw std::runtime_error("Invalid D3D9 lock pitch");
    uint64_t size=uint64_t(native.Pitch)*rows;if(size>0x7fffffff)throw std::runtime_error("D3D9 lock allocation too large");
    uint32_t temporary=allocateGuest(size);
    if(!(flags&D3DLOCK_DISCARD))for(uint32_t row=0;row<rows;++row)std::memcpy(static_cast<uint8_t*>(pointer(temporary))+row*native.Pitch,static_cast<const uint8_t*>(native.pBits)+row*native.Pitch,bytes);
    resourceLocks.emplace(lockKey(address,subresource),ResourceLock{native.pBits,temporary,static_cast<uint32_t>(size),static_cast<uint32_t>(native.Pitch),bytes,rows,flags});
    write(output,native.Pitch);write(output+4,temporary);return D3D_OK;
}
uint64_t lockClock(){return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());}
// Writes the changed chunks of a shadowed buffer lock back (see BufferShadow).
void shadowWriteBack(BufferShadow& sh,const ResourceLock& l){
    if(l.flags&D3DLOCK_READONLY)return;
    const uint8_t* shadow=static_cast<const uint8_t*>(pointer(sh.guest));uint8_t* mirror=sh.mirror.data();
    uint8_t* native=static_cast<uint8_t*>(l.native)-l.bufferOffset;          // indexed by buffer offset
    const uint32_t begin=l.bufferOffset,end=l.bufferOffset+l.size;
    uint32_t runStart=0;bool inRun=false;
    auto flush=[&](uint32_t a,uint32_t b){std::memcpy(native+a,shadow+a,b-a);std::memcpy(mirror+a,shadow+a,b-a);lockStats.bytesOut+=b-a;};
    for(uint32_t block=begin&~4095u;block<end;block+=4096){
        uint32_t a=std::max(begin,block),b=std::min(end,block+4096);
        uint64_t& word=sh.valid[block>>12];
        uint32_t c0=(a-block)>>6,c1=(b-block+63)>>6;
        uint64_t mask=c1-c0==64?~0ull:((1ull<<(c1-c0))-1)<<c0;
        if((word&mask)==mask&&std::memcmp(shadow+a,mirror+a,b-a)==0){if(inRun){flush(runStart,a);inRun=false;}continue;}
        for(uint32_t c=c0;c<c1;++c){
            uint32_t ca=std::max(a,block+c*64),cb=std::min(b,block+c*64+64);
            bool dirty=!(word>>c&1)||std::memcmp(shadow+ca,mirror+ca,cb-ca)!=0;
            if(dirty){if(!inRun){runStart=ca;inRun=true;}}
            else if(inRun){flush(runStart,ca);inRun=false;}
            if(cb-ca==64)word|=1ull<<c;                                     // whole chunk now matches the native buffer
        }
    }
    if(inRun)flush(runStart,end);
}
void copyLockBack(uint32_t address,uint32_t subresource){
    auto lock=resourceLocks.find(lockKey(address,subresource));if(lock==resourceLocks.end())throw std::runtime_error("D3D9 unlock without guest lock");
    auto& data=lock->second;
    if(data.shadow){
        uint64_t t0=lockClock();auto sh=bufferShadows.find(address);if(sh!=bufferShadows.end())shadowWriteBack(sh->second,data);
        lockStats.ns+=lockClock()-t0;return;
    }
    uint64_t t0=data.buffer?lockClock():0;
    if(data.buffer&&!(data.flags&D3DLOCK_READONLY))lockStats.bytesOut+=data.size;if(!(data.flags&D3DLOCK_READONLY))for(uint32_t slice=0;slice<data.depth;++slice)for(uint32_t row=0;row<data.rows;++row)
        if(!data.compressed.texture)std::memcpy(static_cast<uint8_t*>(data.native)+slice*data.slicePitch+row*data.pitch,static_cast<const uint8_t*>(pointer(data.guest))+slice*data.slicePitch+row*data.pitch,data.rowBytes);
    if(data.compressed.texture&&!(data.flags&D3DLOCK_READONLY)){
        auto& texture=*data.compressed.texture;auto& raw=texture.bytes(data.compressed.face,data.compressed.level);
        uint32_t offset=(data.rectangle.top/4)*data.pitch+(data.rectangle.left/4)*texture.blockBytes();
        for(uint32_t row=0;row<data.rows;++row)std::memcpy(raw.data()+offset+row*data.pitch,static_cast<const uint8_t*>(pointer(data.guest))+row*data.pitch,data.rowBytes);
        // The native A8B8G8R8 surface was locked at the rectangle's top-left (D3DLOCKED_RECT
        // pBits semantics), so back out its base first. Rewrite the WHOLE mip from a full-mip
        // decode rather than only the locked rectangle: with partial (block-aligned) locks the
        // region outside this unlock would otherwise keep the uninitialised CreateTexture memory
        // (stale/garbage), because the earlier code wrote only the locked rect back.
        uint32_t width=texture.mipWidth(data.compressed.level),height=texture.mipHeight(data.compressed.level);
        auto pixels=decodeDXT(texture.mode(),width,height,raw.data(),raw.size());
        uint8_t* mipBase=static_cast<uint8_t*>(data.native)-data.rectangle.top*data.nativePitch-data.rectangle.left*4;
        for(uint32_t row=0;row<height;++row)
            std::memcpy(mipBase+row*data.nativePitch,pixels.data()+size_t(row)*width*4,width*4);
    }
    if(data.buffer)lockStats.ns+=lockClock()-t0;
}

void releaseLock(uint32_t address,uint32_t subresource){auto lock=resourceLocks.find(lockKey(address,subresource));if(lock!=resourceLocks.end()){if(!lock->second.shadow)freeGuest(lock->second.guest);resourceLocks.erase(lock);}}
HRESULT lockTexture(uint32_t address,uint32_t level,uint32_t output,const RECT* rect,uint32_t flags){
    if(!output||resourceLocks.count(lockKey(address,level)))return D3DERR_INVALIDCALL;
    auto texture=nativeObject<IDirect3DTexture9>(address);D3DSURFACE_DESC desc{};HRESULT status=texture->GetLevelDesc(level,&desc);if(FAILED(status))return status;
    D3DLOCKED_RECT lock{};status=texture->LockRect(level,&lock,rect,flags);if(FAILED(status))return status;
    return lockPixels(address,level,desc,lock,rect,flags,output);
}
HRESULT lockCube(uint32_t address,uint32_t face,uint32_t level,uint32_t output,const RECT* rect,uint32_t flags){
    uint32_t subresource=face*32+level;if(!output||resourceLocks.count(lockKey(address,subresource)))return D3DERR_INVALIDCALL;
    auto texture=nativeObject<IDirect3DCubeTexture9>(address);D3DSURFACE_DESC desc{};HRESULT status=texture->GetLevelDesc(level,&desc);if(FAILED(status))return status;
    D3DLOCKED_RECT lock{};status=texture->LockRect(static_cast<D3DCUBEMAP_FACES>(face),level,&lock,rect,flags);if(FAILED(status))return status;
    return lockPixels(address,subresource,desc,lock,rect,flags,output);
}
HRESULT lockSurface(uint32_t address,uint32_t output,const RECT* rect,uint32_t flags){
    if(!output||resourceLocks.count(lockKey(address,0)))return D3DERR_INVALIDCALL;
    auto surface=nativeObject<IDirect3DSurface9>(address);D3DSURFACE_DESC desc{};HRESULT status=surface->GetDesc(&desc);if(FAILED(status))return status;
    D3DLOCKED_RECT lock{};status=surface->LockRect(&lock,rect,flags);if(FAILED(status))return status;return lockPixels(address,0,desc,lock,rect,flags,output);
}
template<class Buffer,class Desc>HRESULT lockBuffer(uint32_t address,uint32_t offset,uint32_t size,uint32_t output,uint32_t flags){
    if(!output||resourceLocks.count(lockKey(address,0)))return D3DERR_INVALIDCALL;
    auto buffer=nativeObject<Buffer>(address);Desc desc{};HRESULT status=buffer->GetDesc(&desc);if(FAILED(status))return status;
    void* native=nullptr;status=buffer->Lock(offset,size,&native,flags);if(FAILED(status))return status;
    if(!size)size=desc.Size-offset;
    uint64_t t0=lockClock();++lockStats.locks;
    if(bufferShadowEnabled()&&(desc.Usage&D3DUSAGE_DYNAMIC)&&desc.Size<=(4u<<20)&&offset<=desc.Size&&size<=desc.Size-offset){
        auto& sh=bufferShadows[address];
        if(!sh.guest){sh.guest=allocateGuest(desc.Size);sh.size=desc.Size;sh.mirror.assign(desc.Size,0);sh.valid.assign((desc.Size+4095)/4096,0);}
        if(flags&D3DLOCK_DISCARD)std::fill(sh.valid.begin(),sh.valid.end(),0);   // new backing memory: contents unknown
        ResourceLock l{native,sh.guest+offset,size,size,size,1,flags};l.buffer=true;l.shadow=true;l.bufferOffset=offset;
        resourceLocks.emplace(lockKey(address,0),l);write(output,sh.guest+offset);
        ++lockStats.shadowLocks;lockStats.ns+=lockClock()-t0;return D3D_OK;
    }
    uint32_t temporary=allocateGuest(size);
    if(!(flags&D3DLOCK_DISCARD)){std::memcpy(pointer(temporary),native,size);lockStats.bytesIn+=size;}
    ResourceLock l{native,temporary,size,size,size,1,flags};l.buffer=true;
    resourceLocks.emplace(lockKey(address,0),l);write(output,temporary);lockStats.ns+=lockClock()-t0;return D3D_OK;
}

// Volume textures (D3DLOCKED_BOX: RowPitch, SlicePitch, pBits): the guest gets a staging copy with
// the native pitches, written back on UnlockBox. Subresource = level (volume texture) or 0 (volume).
HRESULT lockVolumePixels(uint32_t address,uint32_t subresource,const D3DVOLUME_DESC& desc,const D3DLOCKED_BOX& native,const D3DBOX* box,uint32_t flags,uint32_t output){
    uint32_t width=box?box->Right-box->Left:desc.Width,height=box?box->Bottom-box->Top:desc.Height,depth=box?box->Back-box->Front:desc.Depth;
    uint32_t rows=blockCompressed(desc.Format)?(height+3)/4:height,bytes=rowBytes(desc.Format,width);
    if(native.RowPitch<=0||static_cast<uint32_t>(native.RowPitch)<bytes||!rows||!depth)throw std::runtime_error("Invalid D3D9 volume lock pitch");
    uint32_t slice=native.SlicePitch>0?uint32_t(native.SlicePitch):uint32_t(native.RowPitch)*rows;
    uint64_t size=uint64_t(slice)*depth;if(size>0x7fffffff)throw std::runtime_error("D3D9 volume lock allocation too large");
    uint32_t temporary=allocateGuest(uint32_t(size));
    if(!(flags&D3DLOCK_DISCARD))for(uint32_t z=0;z<depth;++z)for(uint32_t row=0;row<rows;++row)
        std::memcpy(static_cast<uint8_t*>(pointer(temporary))+z*slice+row*native.RowPitch,static_cast<const uint8_t*>(native.pBits)+z*slice+row*native.RowPitch,bytes);
    ResourceLock l{native.pBits,temporary,uint32_t(size),uint32_t(native.RowPitch),bytes,rows,flags};l.slicePitch=slice;l.depth=depth;
    resourceLocks.emplace(lockKey(address,subresource),l);
    write(output,native.RowPitch);write(output+4,slice);write(output+8,temporary);return D3D_OK;
}
HRESULT lockVolumeTexture(uint32_t address,uint32_t level,uint32_t output,const D3DBOX* box,uint32_t flags){
    if(!output||resourceLocks.count(lockKey(address,level)))return D3DERR_INVALIDCALL;
    auto texture=static_cast<IDirect3DVolumeTexture9*>(objects.at(address).native);D3DVOLUME_DESC desc{};HRESULT status=texture->GetLevelDesc(level,&desc);if(FAILED(status))return status;
    D3DLOCKED_BOX lock{};status=texture->LockBox(level,&lock,box,flags);if(FAILED(status))return status;
    return lockVolumePixels(address,level,desc,lock,box,flags,output);
}
HRESULT lockVolume(uint32_t address,uint32_t output,const D3DBOX* box,uint32_t flags){
    if(!output||resourceLocks.count(lockKey(address,0)))return D3DERR_INVALIDCALL;
    auto volume=static_cast<IDirect3DVolume9*>(objects.at(address).native);D3DVOLUME_DESC desc{};HRESULT status=volume->GetDesc(&desc);if(FAILED(status))return status;
    D3DLOCKED_BOX lock{};status=volume->LockBox(&lock,box,flags);if(FAILED(status))return status;
    return lockVolumePixels(address,0,desc,lock,box,flags,output);
}
