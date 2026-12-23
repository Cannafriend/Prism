/**
 * @file llvertexbuffer.cpp
 * @brief LLVertexBuffer implementation
 *
 * $LicenseInfo:firstyear=2003&license=viewerlgpl$
 * Second Life Viewer Source Code
 * Copyright (C) 2010, Linden Research, Inc.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation;
 * version 2.1 of the License only.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 *
 * Linden Research, Inc., 945 Battery Street, San Francisco, CA  94111  USA
 * $/LicenseInfo$
 */

#include "linden_common.h"

#include "llfasttimer.h"
#include "llapp.h"
#include "llsys.h"
#include "llvertexbuffer.h"
#include "llrendertarget.h"
#include "llglheaders.h"
#include "llrender.h"
#include "llvector4a.h"
#include "llshadermgr.h"
#include "llglslshader.h"
#include "llmemory.h"
#include <atomic> // </FS:Beq> Unique layout identities across render threads.

//Next Highest Power Of Two
//helper function, returns first number > v that is a power of 2, or v if v is already a power of 2
U32 nhpo2(U32 v)
{
    U32 r = 1;
    while (r < v) {
        r *= 2;
    }
    return r;
}

//which power of 2 is i?
//assumes i is a power of 2 > 0
U32 wpo2(U32 i)
{
    llassert(i > 0);
    llassert(nhpo2(i) == i);

    U32 r = 0;

    while (i >>= 1) ++r;

    return r;
}

struct CompareMappedRegion
{
    bool operator()(const LLVertexBuffer::MappedRegion& lhs, const LLVertexBuffer::MappedRegion& rhs) const
    {
        return lhs.mStart < rhs.mStart;
    }
};

//============================================================================
// Pool of reusable VertexBuffer state

// batch calls to glGenBuffers
static GLuint gen_buffer()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;

    GLuint ret = 0;
    constexpr U32 pool_size = 4096;

    thread_local static GLuint sNamePool[pool_size];
    thread_local static U32 sIndex = 0;

    if (sIndex == 0)
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_VERTEX("gen buffer");
        sIndex = pool_size;
#if !LL_DARWIN
        if (!gGLManager.mIsAMD)
        {
            glGenBuffers(pool_size, sNamePool);
        }
        else
#endif
        { // work around for AMD driver bug
            for (U32 i = 0; i < pool_size; ++i)
            {
                glGenBuffers(1, sNamePool + i);
            }
        }
    }

    ret = sNamePool[--sIndex];
    return ret;
}

static void delete_buffers(S32 count, GLuint* buffers)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;
    // wait a few frames before actually deleting the buffers to avoid
    // synchronization issues with the GPU
    constexpr U32 BUCKET_COUNT = 4;
    static std::vector<GLuint> sFreeList[BUCKET_COUNT];

    if (gGLManager.mInited)
    {
        if (LLApp::isExiting())
        {
            // wglDeleteContext / context teardown will reclaim all GL buffer objects in one driver call.
            for (U32 i = 0; i < BUCKET_COUNT; ++i)
            {
                sFreeList[i].resize(0);
            }
            return;
        }
        // Move current frame to free list
        U32 idx = LLImageGL::sFrameCount % BUCKET_COUNT;

        for (S32 i = 0; i < count; ++i)
        {
            sFreeList[idx].push_back(buffers[i]);
        }

        // Clear frame -3 (equals +1), this idx will be written over on the next call
        idx = (LLImageGL::sFrameCount + 1) % BUCKET_COUNT;

        if (!sFreeList[idx].empty())
        {
            glDeleteBuffers((GLsizei)sFreeList[idx].size(), sFreeList[idx].data());
            sFreeList[idx].resize(0);
        }
    }
}


// VBO Pool interface
class LLVBOPool
{
    public:
    virtual ~LLVBOPool() = default;
    virtual void allocate(GLenum type, U32 size, GLuint& name, U8*& data) = 0;
    virtual void free(GLenum type, U32 size, GLuint name, U8* data) = 0;
    virtual U64 getVramBytesUsed() = 0;
};

// VBO Pool for Apple GPUs (as in M1/M2 etc, not Intel macs)
// Effectively disables VBO pooling
class LLAppleVBOPool final: public LLVBOPool
{
public:
    U64 mAllocated = 0;

    U64 getVramBytesUsed() override
    {
        return mAllocated;
    }

    void allocate(GLenum type, U32 size, GLuint& name, U8*& data) override
    {
        LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;
        STOP_GLERROR;
        llassert(type == GL_ARRAY_BUFFER || type == GL_ELEMENT_ARRAY_BUFFER);
        llassert(name == 0); // non zero name indicates a gl name that wasn't freed
        llassert(data == nullptr);  // non null data indicates a buffer that wasn't freed
        llassert(size >= 2);  // any buffer size smaller than a single index is nonsensical

        mAllocated += size;

        { //allocate a new buffer
            LL_PROFILE_GPU_ZONE("vbo alloc");
            // ON OS X, we don't allocate a VBO until the last possible moment
            // in unmapBuffer
            data = (U8*) ll_aligned_malloc_16(size);
            STOP_GLERROR;
        }
    }

    void free(GLenum type, U32 size, GLuint name, U8* data) override
    {
        LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;
        llassert(type == GL_ARRAY_BUFFER || type == GL_ELEMENT_ARRAY_BUFFER);
        llassert(size >= 2);

        if (data)
        {
            ll_aligned_free_16(data);
        }

        mAllocated -= size;
        STOP_GLERROR;
        if (name)
        {
            delete_buffers(1, &name);
        }
        STOP_GLERROR;
    }
};

// VBO Pool for GPUs that benefit from VBO pooling
class LLDefaultVBOPool final : public LLVBOPool
{
public:
    typedef std::chrono::steady_clock::time_point Time;
    struct Entry
    {
        U8* mData;
        GLuint mGLName;
        Time mAge;
    };

    ~LLDefaultVBOPool() override
    {
        clear();
    }

    typedef std::unordered_map<U32, std::list<Entry>> Pool;

    Pool mVBOPool;
    Pool mIBOPool;

    U32 mTouchCount = 0;

    U64 mDistributed = 0;
    U64 mAllocated = 0;
    U64 mReserved = 0;
    U32 mMisses = 0;
    U32 mHits = 0;

    U64 getVramBytesUsed() override
    {
        return mAllocated + mReserved;
    }

    // increase the size to some common value (e.g. a power of two) to increase hit rate
    void adjustSize(U32& size)
    {
        // size = nhpo2(size);  // (193/303)/580 MB (distributed/allocated)/reserved in VBO Pool. Overhead: 66 percent. Hit rate: 77 percent

        //(245/276)/385 MB (distributed/allocated)/reserved in VBO Pool. Overhead: 57 percent. Hit rate: 69 percent
        //(187/209)/397 MB (distributed/allocated)/reserved in VBO Pool. Overhead: 112 percent. Hit rate: 76 percent
        U32 block_size = llmax(nhpo2(size) / 8, (U32) 16);
        size += block_size - (size % block_size);
    }

    void allocate(GLenum type, U32 size, GLuint& name, U8*& data) override
    {
        LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;
        llassert(type == GL_ARRAY_BUFFER || type == GL_ELEMENT_ARRAY_BUFFER);
        llassert(name == 0); // non zero name indicates a gl name that wasn't freed
        llassert(data == nullptr);  // non null data indicates a buffer that wasn't freed
        llassert(size >= 2);  // any buffer size smaller than a single index is nonsensical

        mDistributed += size;
        adjustSize(size);
        mAllocated += size;

        auto& pool = type == GL_ELEMENT_ARRAY_BUFFER ? mIBOPool : mVBOPool;

        Pool::iterator iter = pool.find(size);
        if (iter == pool.end())
        { // cache miss, allocate a new buffer
            LL_PROFILE_ZONE_NAMED_CATEGORY_VERTEX("vbo pool miss");
            LL_PROFILE_GPU_ZONE("vbo alloc");

            mMisses++;
            name = gen_buffer();
            if (type == GL_ELEMENT_ARRAY_BUFFER)
            {
                LLVertexBuffer::bindDefaultVAO();
            }
            glBindBuffer(type, name);
            glBufferData(type, size, nullptr, GL_DYNAMIC_DRAW);
            if (type == GL_ELEMENT_ARRAY_BUFFER)
            {
                LLVertexBuffer::sGLRenderIndices = name;
            }
            else
            {
                LLVertexBuffer::sGLRenderBuffer = name;
            }

            data = (U8*)ll_aligned_malloc_16(size);
        }
        else
        {
            mHits++;
            llassert(mReserved >= size); // assert if accounting gets messed up
            mReserved -= size;

            std::list<Entry>& entries = iter->second;
            Entry& entry = entries.back();
            name = entry.mGLName;
            data = entry.mData;

            entries.pop_back();
            if (entries.empty())
            {
                pool.erase(iter);
            }
        }

        clean();
    }

    void free(GLenum type, U32 size, GLuint name, U8* data) override
    {
        LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;
        llassert(type == GL_ARRAY_BUFFER || type == GL_ELEMENT_ARRAY_BUFFER);
        llassert(size >= 2);
        llassert(name != 0);
        llassert(data != nullptr);

        clean();

        llassert(mDistributed >= size);
        mDistributed -= size;
        adjustSize(size);
        llassert(mAllocated >= size);
        mAllocated -= size;
        mReserved += size;

        auto& pool = type == GL_ELEMENT_ARRAY_BUFFER ? mIBOPool : mVBOPool;

        Pool::iterator iter = pool.find(size);

        if (iter == pool.end())
        {
            std::list<Entry> newlist;
            newlist.push_front({ data, name, std::chrono::steady_clock::now() });
            pool[size] = newlist;
        }
        else
        {
            iter->second.push_front({ data, name, std::chrono::steady_clock::now() });
        }

    }

    // clean periodically (clean gets called for every alloc/free)
    void clean()
    {
        mTouchCount++;
        if (mTouchCount < 1024) // clean every 1k touches
        {
            return;
        }
        mTouchCount = 0;

        LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;

        std::unordered_map<U32, std::list<Entry>>* pools[] = { &mVBOPool, &mIBOPool };

        using namespace std::chrono_literals;

        Time cutoff = std::chrono::steady_clock::now() - 5s;

        for (auto* pool : pools)
        {
            for (Pool::iterator iter = pool->begin(); iter != pool->end(); )
            {
                auto& entries = iter->second;

                while (!entries.empty() && entries.back().mAge < cutoff)
                {
                    LL_PROFILE_ZONE_NAMED_CATEGORY_VERTEX("vbo cache timeout");
                    auto& entry = entries.back();
                    ll_aligned_free_16(entry.mData);
                    delete_buffers(1, &entry.mGLName);
                    llassert(mReserved >= iter->first);
                    mReserved -= iter->first;
                    entries.pop_back();

                }

                if (entries.empty())
                {
                    iter = pool->erase(iter);
                }
                else
                {
                    ++iter;
                }
            }
        }
    }

    void clear()
    {
        for (auto& entries : mIBOPool)
        {
            for (auto& entry : entries.second)
            {
                ll_aligned_free_16(entry.mData);
                delete_buffers(1, &entry.mGLName);
            }
        }

        for (auto& entries : mVBOPool)
        {
            for (auto& entry : entries.second)
            {
                ll_aligned_free_16(entry.mData);
                delete_buffers(1, &entry.mGLName);
            }
        }

        mReserved = 0;

        mIBOPool.clear();
        mVBOPool.clear();
    }
};

static LLVBOPool* sVBOPool = nullptr;

void LLVertexBufferData::draw()
{
    if (!mVB)
    {
        llassert(false);
        // Not supposed to happen, check buffer generation
        return;
    }

    if (mTexName)
    {
        gGL.getTexUnit(0)->bindManual(LLTexUnit::TT_TEXTURE, mTexName);
    }
    else
    {
        gGL.getTexUnit(0)->unbind(LLTexUnit::TT_TEXTURE);
    }

    mVB->setBuffer();
    mVB->drawArrays(mMode, 0, mCount);
}

//============================================================================

//static
U64 LLVertexBuffer::getBytesAllocated()
{
    return sVBOPool ? sVBOPool->getVramBytesUsed() : 0;
}

//============================================================================
//
//static
U32 LLVertexBuffer::sGLRenderBuffer = 0;
U32 LLVertexBuffer::sGLRenderIndices = 0;
U32 LLVertexBuffer::sDefaultVAO = 0;
U32 LLVertexBuffer::sBoundVAO = 0;
U32 LLVertexBuffer::sLastMask = 0;
U32 LLVertexBuffer::sVertexCount = 0;
U32 LLVertexBuffer::sCurrentBoneBaseInstance = 0;

namespace
{
    inline U32 bitScanForward(U32 mask)
    {
        unsigned long idx = 0;
#ifdef _MSC_VER
        _BitScanForward(&idx, mask);
#else
        idx = static_cast<unsigned long>(__builtin_ctz(mask));
#endif
        return static_cast<U32>(idx);
    }

    inline U32 bitScanReverse(U32 mask)
    {
        unsigned long idx = 0;
#ifdef _MSC_VER
        _BitScanReverse(&idx, mask);
#else
        idx = static_cast<unsigned long>(31 - __builtin_clz(mask));
#endif
        return static_cast<U32>(idx);
    }

    inline U32 popCount32(U32 mask)
    {
#ifdef _MSC_VER
        return __popcnt(mask);
#else
        return static_cast<U32>(__builtin_popcount(mask));
#endif
    }

    // Shared SoA Mega-VBO / Mega-IBO Arenas for rigged attachment and static world geometry.
    // Every buffer sub-allocates [baseVertex, baseVertex + nverts) across SoA GPU attribute
    // buffers and [firstIndex, firstIndex + nindices) in a shared U16 index buffer, allowing
    // entire passes to render with 1 bind + baseVertex MDI.
    constexpr U32 kStaticMegaSupportedMask =
        LLVertexBuffer::MAP_VERTEX | LLVertexBuffer::MAP_NORMAL |
        LLVertexBuffer::MAP_TEXCOORD0 | LLVertexBuffer::MAP_TEXCOORD1 | LLVertexBuffer::MAP_TEXCOORD2 |
        LLVertexBuffer::MAP_COLOR | LLVertexBuffer::MAP_EMISSIVE |
        LLVertexBuffer::MAP_TANGENT | LLVertexBuffer::MAP_TEXTURE_INDEX;

    constexpr U32 kMegaSupportedMask = kStaticMegaSupportedMask | LLVertexBuffer::MAP_WEIGHT4;

    // Default (8 GB tier) max capacities; arenas start small (~151 MB total) and grow on demand via GPU-to-GPU copy.
    constexpr U32 kRiggedMegaInitVerts     = 1048576u;  // 1.0M rigged verts (~96 MB across 9 SoA buffers)
    constexpr U32 kRiggedMegaInitIndices   = 5242880u;  // 5.0M U16 indices (10 MB)
    constexpr U32 kStaticMegaInitVerts     = 524288u;   // 512K static verts (~40 MB across 8 SoA buffers)
    constexpr U32 kStaticMegaInitIndices   = 2621440u;  // 2.5M U16 indices (5 MB)

    constexpr U32 kRiggedMegaVertCapacity  = 8388608u;  // 8.0M rigged verts max (8 GB tier)
    constexpr U32 kRiggedMegaIndexCapacity = 41943040u; // 40.0M U16 indices max (8 GB tier)
    constexpr U32 kStaticMegaVertCapacity  = 2097152u;  // 2.0M static verts max (8 GB tier)
    constexpr U32 kStaticMegaIndexCapacity = 10485760u; // 10.0M U16 indices max (8 GB tier)

    inline void selectMegaArenaTier(bool rigged, U32& outVerts, U32& outIndices)
    {
        const U32 vram_mb = (gGLManager.mVRAM > 0u)
            ? gGLManager.mVRAM
            : (gGLManager.mVRAMDetected > 0 ? static_cast<U32>(gGLManager.mVRAMDetected) : 8192u);
        if (vram_mb >= 11000u)
        {
            outVerts   = rigged ? 12582912u : 3145728u;  // 12M / 3M verts
            outIndices = rigged ? 62914560u : 16777216u; // 60M / 16M indices
        }
        else if (vram_mb >= 7500u)
        {
            outVerts   = rigged ? kRiggedMegaVertCapacity  : kStaticMegaVertCapacity;
            outIndices = rigged ? kRiggedMegaIndexCapacity : kStaticMegaIndexCapacity;
        }
        else if (vram_mb >= 5500u)
        {
            outVerts   = rigged ? 5242880u  : 1572864u;  // 5M / 1.5M verts
            outIndices = rigged ? 31457280u : 8388608u;  // 30M / 8M indices
        }
        else
        {
            outVerts   = rigged ? 2621440u  : 1048576u;  // 2.5M / 1M verts
            outIndices = rigged ? 16777216u : 5242880u;  // 16M / 5M indices
        }
    }

    static constexpr U32 kMegaStaticAttrLocs[] = {
        LLVertexBuffer::TYPE_VERTEX,
        LLVertexBuffer::TYPE_NORMAL,
        LLVertexBuffer::TYPE_TEXCOORD0,
        LLVertexBuffer::TYPE_TEXCOORD1,
        LLVertexBuffer::TYPE_TEXCOORD2,
        LLVertexBuffer::TYPE_COLOR,
        LLVertexBuffer::TYPE_EMISSIVE,
        LLVertexBuffer::TYPE_TANGENT,
    };

    void invalidateMegaArenaBindCache(bool reset_preskin);
    U64 sBoneRingBytesAllocated = 0u;

    struct FreeSpan
    {
        U32 offset;
        U32 count;
    };

    struct PendingFreeSpan
    {
        U32 offset;
        U32 count;
        U32 freeFrame;
    };

    inline U32 megaAttrStride(U32 loc)
    {
        return LLVertexBuffer::sTypeSize[loc];
    }

    inline void uploadMegaAttrRange(GLuint buf, U32 loc, S32 base_vert, U32 sub_off, U32 sub_len, const U8* src_ptr)
    {
        const U32 stride = LLVertexBuffer::sTypeSize[loc];
        glNamedBufferSubData(
            buf,
            static_cast<GLintptr>(base_vert) * static_cast<GLintptr>(stride) + static_cast<GLintptr>(sub_off),
            static_cast<GLsizeiptr>(sub_len),
            src_ptr);
    }

    struct MegaArena
    {
        U32 vertCapacity = 0;
        U32 indexCapacity = 0;
        U32 initVertCapacity = 0;
        U32 initIndexCapacity = 0;
        U32 maxVertCapacity = 0;
        U32 maxIndexCapacity = 0;
        bool hasWeight4 = false;
        const char* label = "";
        bool initialized = false;
        bool failed = false;
        GLuint attrBuf[LLVertexBuffer::TYPE_MAX] = {};
        GLuint indexBuf = 0;
        U32 curFrame = 0;
        U32 trimAfterFrame = 0;
        bool trimRequested = false;
        U32 usedVerts = 0;
        U32 usedIndices = 0;
        U64 failVerts = 0;
        U64 failIndices = 0;
        std::vector<FreeSpan> freeVerts;
        std::vector<FreeSpan> freeIndices;
        std::vector<PendingFreeSpan> pendingVerts;
        std::vector<PendingFreeSpan> pendingIndices;

        MegaArena(U32 vcap, U32 icap, bool weight4, const char* name)
            : vertCapacity(vcap), indexCapacity(icap), maxVertCapacity(vcap), maxIndexCapacity(icap), hasWeight4(weight4), label(name)
        {
        }

        U64 getBytesAllocated() const
        {
            if (!initialized) return 0u;
            U64 total = static_cast<U64>(indexCapacity) * 2u;
            for (U32 loc : kMegaStaticAttrLocs)
            {
                if (attrBuf[loc])
                {
                    total += static_cast<U64>(vertCapacity) * static_cast<U64>(megaAttrStride(loc));
                }
            }
            if (hasWeight4 && attrBuf[LLVertexBuffer::TYPE_WEIGHT4])
            {
                total += static_cast<U64>(vertCapacity) * static_cast<U64>(LLVertexBuffer::sTypeSize[LLVertexBuffer::TYPE_WEIGHT4]);
            }
            return total;
        }

        bool ensureInit()
        {
            if (initialized) return true;
            if (failed) return false;
            if (gGLManager.mIsApple || !glNamedBufferSubData || !glBufferStorage
                || !glVertexAttribFormat || !glVertexAttribIFormat || !glVertexAttribBinding
                || !glBindVertexBuffer || !glDrawElementsInstancedBaseVertexBaseInstance)
            {
                failed = true;
                return false;
            }

            selectMegaArenaTier(hasWeight4, maxVertCapacity, maxIndexCapacity);
            const U32 base_v = hasWeight4 ? kRiggedMegaInitVerts : kStaticMegaInitVerts;
            const U32 base_i = hasWeight4 ? kRiggedMegaInitIndices : kStaticMegaInitIndices;
            initVertCapacity  = glCopyNamedBufferSubData ? llmin(base_v, maxVertCapacity)  : maxVertCapacity;
            initIndexCapacity = glCopyNamedBufferSubData ? llmin(base_i, maxIndexCapacity) : maxIndexCapacity;
            vertCapacity  = initVertCapacity;
            indexCapacity = initIndexCapacity;

            glGenBuffers(1, &indexBuf);
            if (!indexBuf) { failed = true; return false; }
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, indexBuf);
            glBufferStorage(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(indexCapacity) * 2, nullptr, GL_DYNAMIC_STORAGE_BIT);
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            LLVertexBuffer::sGLRenderIndices = 0;

            for (U32 loc : kMegaStaticAttrLocs)
            {
                GLuint b = 0;
                glGenBuffers(1, &b);
                if (!b) { cleanup(); failed = true; return false; }
                attrBuf[loc] = b;
                glBindBuffer(GL_ARRAY_BUFFER, b);
                glBufferStorage(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vertCapacity) * static_cast<GLsizeiptr>(megaAttrStride(loc)), nullptr, GL_DYNAMIC_STORAGE_BIT);
            }
            if (hasWeight4)
            {
                GLuint b = 0;
                glGenBuffers(1, &b);
                if (!b) { cleanup(); failed = true; return false; }
                attrBuf[LLVertexBuffer::TYPE_WEIGHT4] = b;
                glBindBuffer(GL_ARRAY_BUFFER, b);
                glBufferStorage(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vertCapacity) * LLVertexBuffer::sTypeSize[LLVertexBuffer::TYPE_WEIGHT4], nullptr, GL_DYNAMIC_STORAGE_BIT);
            }
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            LLVertexBuffer::sGLRenderBuffer = 0;

            freeVerts.clear();
            freeVerts.push_back({ 0u, vertCapacity });
            freeIndices.clear();
            freeIndices.push_back({ 0u, indexCapacity });
            pendingVerts.clear();
            pendingIndices.clear();
            trimRequested = false;
            trimAfterFrame = 0u;
            initialized = true;
            LL_INFOS("RenderInit") << "Initialized " << label << " Mega-VBO Arena (" << vertCapacity << "/" << maxVertCapacity
                                   << " verts, " << indexCapacity << "/" << maxIndexCapacity << " indices, "
                                   << (getBytesAllocated() / (1024u * 1024u)) << " MB)" << LL_ENDL;
            return true;
        }

        bool reallocateVerts(U32 newCap, U32 copyVerts)
        {
            if (!glCopyNamedBufferSubData || newCap == vertCapacity || newCap == 0u) return false;

            GLuint newAttr[LLVertexBuffer::TYPE_MAX] = {};
            auto abortNew = [&]() {
                for (U32 i = 0; i < LLVertexBuffer::TYPE_MAX; ++i)
                {
                    if (newAttr[i]) glDeleteBuffers(1, &newAttr[i]);
                }
                glBindBuffer(GL_ARRAY_BUFFER, 0);
                LLVertexBuffer::sGLRenderBuffer = 0;
            };

            while (glGetError() != GL_NO_ERROR) {}

            auto allocOne = [&](U32 loc) -> bool {
                GLuint b = 0;
                glGenBuffers(1, &b);
                if (!b) return false;
                newAttr[loc] = b;
                const GLsizeiptr stride = static_cast<GLsizeiptr>(megaAttrStride(loc));
                glBindBuffer(GL_ARRAY_BUFFER, b);
                glBufferStorage(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(newCap) * stride, nullptr, GL_DYNAMIC_STORAGE_BIT);
                if (glGetError() != GL_NO_ERROR) return false;
                if (copyVerts > 0u && attrBuf[loc])
                {
                    glCopyNamedBufferSubData(attrBuf[loc], b, 0, 0, static_cast<GLsizeiptr>(copyVerts) * stride);
                }
                return true;
            };

            for (U32 loc : kMegaStaticAttrLocs)
            {
                if (!allocOne(loc)) { abortNew(); return false; }
            }
            if (hasWeight4)
            {
                if (!allocOne(LLVertexBuffer::TYPE_WEIGHT4)) { abortNew(); return false; }
            }
            glBindBuffer(GL_ARRAY_BUFFER, 0);
            LLVertexBuffer::sGLRenderBuffer = 0;

            for (U32 loc : kMegaStaticAttrLocs)
            {
                if (attrBuf[loc]) glDeleteBuffers(1, &attrBuf[loc]);
                attrBuf[loc] = newAttr[loc];
            }
            if (hasWeight4)
            {
                if (attrBuf[LLVertexBuffer::TYPE_WEIGHT4]) glDeleteBuffers(1, &attrBuf[LLVertexBuffer::TYPE_WEIGHT4]);
                attrBuf[LLVertexBuffer::TYPE_WEIGHT4] = newAttr[LLVertexBuffer::TYPE_WEIGHT4];
            }

            const U32 oldCap = vertCapacity;
            vertCapacity = newCap;
            invalidateMegaArenaBindCache(hasWeight4);
            LL_INFOS("RenderInit") << "Resized " << label << " Mega-VBO Arena verts " << oldCap << " -> " << newCap
                                   << " (" << (getBytesAllocated() / (1024u * 1024u)) << " MB total)" << LL_ENDL;
            return true;
        }

        bool reallocateIndices(U32 newCap, U32 copyIndices)
        {
            if (!glCopyNamedBufferSubData || newCap == indexCapacity || newCap == 0u) return false;

            while (glGetError() != GL_NO_ERROR) {}
            GLuint newIdx = 0;
            glGenBuffers(1, &newIdx);
            if (!newIdx) return false;
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, newIdx);
            glBufferStorage(GL_ELEMENT_ARRAY_BUFFER, static_cast<GLsizeiptr>(newCap) * 2, nullptr, GL_DYNAMIC_STORAGE_BIT);
            if (glGetError() != GL_NO_ERROR)
            {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
                LLVertexBuffer::sGLRenderIndices = 0;
                glDeleteBuffers(1, &newIdx);
                return false;
            }
            if (copyIndices > 0u && indexBuf)
            {
                glCopyNamedBufferSubData(indexBuf, newIdx, 0, 0, static_cast<GLsizeiptr>(copyIndices) * 2);
            }
            glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
            LLVertexBuffer::sGLRenderIndices = 0;

            if (indexBuf) glDeleteBuffers(1, &indexBuf);
            indexBuf = newIdx;
            const U32 oldCap = indexCapacity;
            indexCapacity = newCap;
            invalidateMegaArenaBindCache(false);
            LL_INFOS("RenderInit") << "Resized " << label << " Mega-VBO Arena indices " << oldCap << " -> " << newCap
                                   << " (" << (getBytesAllocated() / (1024u * 1024u)) << " MB total)" << LL_ENDL;
            return true;
        }

        bool growVerts(U32 minNeeded)
        {
            if (!glCopyNamedBufferSubData || vertCapacity >= maxVertCapacity) return false;
            U32 newCap = vertCapacity;
            while (newCap < maxVertCapacity && (newCap - vertCapacity) < minNeeded)
            {
                newCap = (newCap <= maxVertCapacity / 2u) ? (newCap * 2u) : maxVertCapacity;
            }
            if (newCap <= vertCapacity) return false;
            const U32 oldCap = vertCapacity;
            if (!reallocateVerts(newCap, oldCap)) return false;
            releaseSpan(freeVerts, oldCap, newCap - oldCap);
            return true;
        }

        bool growIndices(U32 minNeeded)
        {
            if (!glCopyNamedBufferSubData || indexCapacity >= maxIndexCapacity) return false;
            U32 newCap = indexCapacity;
            while (newCap < maxIndexCapacity && (newCap - indexCapacity) < minNeeded)
            {
                newCap = (newCap <= maxIndexCapacity / 2u) ? (newCap * 2u) : maxIndexCapacity;
            }
            if (newCap <= indexCapacity) return false;
            const U32 oldCap = indexCapacity;
            if (!reallocateIndices(newCap, oldCap)) return false;
            releaseSpan(freeIndices, oldCap, newCap - oldCap);
            return true;
        }

        static U32 computeHighWater(const std::vector<FreeSpan>& freeList, U32 cap, U32 used)
        {
            if (used == 0u) return 0u;
            if (!freeList.empty())
            {
                const FreeSpan& tail = freeList.back();
                if (tail.offset + tail.count == cap)
                {
                    return tail.offset;
                }
            }
            return cap;
        }

        static void truncateTrailingFreeSpan(std::vector<FreeSpan>& freeList, U32 newCap)
        {
            if (!freeList.empty())
            {
                FreeSpan& tail = freeList.back();
                if (tail.offset >= newCap)
                {
                    freeList.pop_back();
                }
                else if (tail.offset + tail.count > newCap)
                {
                    tail.count = newCap - tail.offset;
                }
            }
        }

        void tryShrink()
        {
            if (!initialized || !glCopyNamedBufferSubData) return;
            if (vertCapacity > initVertCapacity && pendingVerts.empty())
            {
                const U32 hw = computeHighWater(freeVerts, vertCapacity, usedVerts);
                if (hw <= vertCapacity / 2u)
                {
                    U32 targetCap = initVertCapacity;
                    while (targetCap < hw && targetCap < vertCapacity)
                    {
                        targetCap = (targetCap <= vertCapacity / 2u) ? (targetCap * 2u) : vertCapacity;
                    }
                    if (targetCap < vertCapacity && reallocateVerts(targetCap, hw))
                    {
                        truncateTrailingFreeSpan(freeVerts, targetCap);
                    }
                }
            }
            if (indexCapacity > initIndexCapacity && pendingIndices.empty())
            {
                const U32 hw = computeHighWater(freeIndices, indexCapacity, usedIndices);
                if (hw <= indexCapacity / 2u)
                {
                    U32 targetCap = initIndexCapacity;
                    while (targetCap < hw && targetCap < indexCapacity)
                    {
                        targetCap = (targetCap <= indexCapacity / 2u) ? (targetCap * 2u) : indexCapacity;
                    }
                    if (targetCap < indexCapacity && reallocateIndices(targetCap, hw))
                    {
                        truncateTrailingFreeSpan(freeIndices, targetCap);
                    }
                }
            }
        }

        void requestTrim()
        {
            if (!initialized) return;
            trimRequested = true;
            trimAfterFrame = curFrame + 8u;
        }

        static void releaseSpan(std::vector<FreeSpan>& list, U32 off, U32 cnt)
        {
            if (cnt == 0) return;
            auto it = std::lower_bound(list.begin(), list.end(), off, [](const FreeSpan& a, U32 o) { return a.offset < o; });
            if (it != list.begin())
            {
                auto prev = it - 1;
                if (prev->offset + prev->count == off)
                {
                    prev->count += cnt;
                    if (it != list.end() && prev->offset + prev->count == it->offset)
                    {
                        prev->count += it->count;
                        list.erase(it);
                    }
                    return;
                }
            }
            if (it != list.end() && off + cnt == it->offset)
            {
                it->offset = off;
                it->count += cnt;
                return;
            }
            list.insert(it, { off, cnt });
        }

        static bool allocSpan(std::vector<FreeSpan>& list, U32 cnt, U32& out_off)
        {
            // Best-fit span selection minimizes fragmentation when avatars rez/LOD-swap
            size_t best_idx = list.size();
            U32 best_cnt = 0xFFFFFFFFu;
            for (size_t i = 0, n = list.size(); i < n; ++i)
            {
                const U32 c = list[i].count;
                if (c >= cnt && c < best_cnt)
                {
                    best_cnt = c;
                    best_idx = i;
                    if (c == cnt)
                    {
                        break;
                    }
                }
            }
            if (best_idx == list.size())
            {
                return false;
            }
            out_off = list[best_idx].offset;
            if (best_cnt == cnt)
            {
                list.erase(list.begin() + static_cast<ptrdiff_t>(best_idx));
            }
            else
            {
                list[best_idx].offset += cnt;
                list[best_idx].count -= cnt;
            }
            return true;
        }

        bool allocate(U32 nverts, U32 nindices, S32& out_base_vert, U32& out_first_idx)
        {
            if (!ensureInit()) return false;
            U32 v_off = 0, i_off = 0;
            if (!allocSpan(freeVerts, nverts, v_off))
            {
                if (!growVerts(nverts) || !allocSpan(freeVerts, nverts, v_off))
                {
                    ++failVerts;
                    return false;
                }
            }
            if (!allocSpan(freeIndices, nindices, i_off))
            {
                if (!growIndices(nindices) || !allocSpan(freeIndices, nindices, i_off))
                {
                    releaseSpan(freeVerts, v_off, nverts);
                    ++failIndices;
                    return false;
                }
            }
            usedVerts += nverts;
            usedIndices += nindices;
            out_base_vert = static_cast<S32>(v_off);
            out_first_idx = i_off;
            return true;
        }

        void deferFree(S32 base_vert, U32 nverts, U32 first_idx, U32 nindices)
        {
            if (!initialized) return;
            if (nverts > 0) pendingVerts.push_back({ static_cast<U32>(base_vert), nverts, curFrame });
            if (nindices > 0) pendingIndices.push_back({ first_idx, nindices, curFrame });
        }

        static void compactPendingSpans(
            std::vector<PendingFreeSpan>& pending,
            std::vector<FreeSpan>& free_list,
            U32& used_count,
            U32 frame_count)
        {
            size_t keep = 0;
            for (size_t i = 0; i < pending.size(); ++i)
            {
                if ((frame_count - pending[i].freeFrame) >= 4u)
                {
                    releaseSpan(free_list, pending[i].offset, pending[i].count);
                    used_count = (used_count >= pending[i].count) ? (used_count - pending[i].count) : 0u;
                }
                else
                {
                    pending[keep++] = pending[i];
                }
            }
            pending.resize(keep);
        }

        void tick(U32 frame_count)
        {
            curFrame = frame_count;
            if (!initialized) return;
            compactPendingSpans(pendingVerts, freeVerts, usedVerts, frame_count);
            compactPendingSpans(pendingIndices, freeIndices, usedIndices, frame_count);
            if (trimRequested && frame_count >= trimAfterFrame && pendingVerts.empty() && pendingIndices.empty())
            {
                trimRequested = false;
                tryShrink();
            }
            else if ((frame_count % 600u) == 0u && pendingVerts.empty() && pendingIndices.empty())
            {
                tryShrink();
            }
        }

        void cleanup()
        {
            const bool exiting = LLApp::isExiting();
            if (indexBuf)
            {
                if (!exiting)
                {
                    glDeleteBuffers(1, &indexBuf);
                }
                indexBuf = 0;
            }
            for (U32 i = 0; i < LLVertexBuffer::TYPE_MAX; ++i)
            {
                if (attrBuf[i])
                {
                    if (!exiting)
                    {
                        glDeleteBuffers(1, &attrBuf[i]);
                    }
                    attrBuf[i] = 0;
                }
            }
            freeVerts.clear();
            freeIndices.clear();
            pendingVerts.clear();
            pendingIndices.clear();
            usedVerts = 0;
            usedIndices = 0;
            failVerts = 0;
            failIndices = 0;
            initialized = false;
            failed = false;
        }
    };

    void uploadMegaAttrOverlap(
        const MegaArena& arena,
        U32 type_mask,
        const U32* offsets,
        U32 num_verts,
        S32 mega_base_vertex,
        U32 start,
        U32 end,
        const U8* src_at_start)
    {
        if (num_verts == 0u || end < start || !src_at_start)
        {
            return;
        }
        const U32 attr_mask = type_mask & ((1u << LLVertexBuffer::TYPE_TEXTURE_INDEX) - 1u);
        for (U32 loc = 0; loc < LLVertexBuffer::TYPE_TEXTURE_INDEX; ++loc)
        {
            if ((attr_mask & (1u << loc)) && arena.attrBuf[loc])
            {
                const U32 stride = LLVertexBuffer::sTypeSize[loc];
                const U32 loc_start = offsets[loc];
                const U32 loc_end = loc_start + num_verts * stride - 1u;
                if (start <= loc_end && end >= loc_start)
                {
                    const U32 ov_start = llmax(start, loc_start);
                    const U32 ov_end = llmin(end, loc_end);
                    const U32 sub_off = ov_start - loc_start;
                    const U32 sub_len = ov_end - ov_start + 1u;
                    uploadMegaAttrRange(
                        arena.attrBuf[loc],
                        loc,
                        mega_base_vertex,
                        sub_off,
                        sub_len,
                        src_at_start + (ov_start - start));
                }
            }
        }
    }

    MegaArena sRiggedMegaArena(kRiggedMegaVertCapacity, kRiggedMegaIndexCapacity, true, "Rigged");
    MegaArena sStaticMegaArena(kStaticMegaVertCapacity, kStaticMegaIndexCapacity, false, "Static");
    LLVertexBuffer::eMegaArenaKind sBoundMegaArenaKind = LLVertexBuffer::MEGA_NONE;
    U32 sMegaArenaBoundMask = 0u;
    bool sMegaArenaEmissiveBound = false;
    bool sMegaArenaPreSkinnedBound = false;

    // GPU Compute Pre-Skinning state for sRiggedMegaArena (1x per frame -> reused by Shadow/PreZ/GBuf/Alpha)
    GLuint sPreSkinPosBuf = 0;
    GLuint sPreSkinNormBuf = 0;
    GLuint sPreSkinTanBuf = 0;
    GLuint sPreSkinTaskBuf = 0;
    U32    sPreSkinTaskCap = 0;
    static constexpr U32 kPreSkinRingFrames = 3u;
    static constexpr U32 kMaxPreSkinTasksPerFrame = 16384u;
    static constexpr size_t kPreSkinTaskRingBytes =
        static_cast<size_t>(kPreSkinRingFrames) * kMaxPreSkinTasksPerFrame * sizeof(LLVertexBuffer::PreSkinTask);
    U8*    sPreSkinTaskMapped = nullptr;
    U32    sPreSkinRingSlot = 0u;
    GLsync sPreSkinRingFences[kPreSkinRingFrames] = {};
    U32    sPreSkinEpoch = 1u;
    GLuint sPreSkinProg = 0;
    GLint  sPreSkinLocNumTasks = -1;
    GLint  sPreSkinLocTotalVerts = -1;
    GLint  sPreSkinLocBatchOffset = -1;
    bool   sPreSkinInited = false;
    bool   sPreSkinFailed = false;
    bool   sRiggedPreSkinActive = false;

    static const char* kPreSkinComputeSrc = R"GLSL(
#version 430 core
layout(local_size_x = 256, local_size_y = 1, local_size_z = 1) in;

layout(std430, binding = 0) readonly buffer AvatarBonePaletteSSBO { vec4 bone_rows[]; };
layout(std430, binding = 1) readonly buffer InPosSSBO    { vec4 in_pos[]; };
layout(std430, binding = 2) readonly buffer InNormSSBO   { vec4 in_norm[]; };
layout(std430, binding = 3) readonly buffer InTanSSBO    { vec4 in_tan[]; };
layout(std430, binding = 4) readonly buffer InWeightSSBO { vec4 in_weight[]; };
layout(std430, binding = 5) writeonly buffer OutPosSSBO  { vec4 out_pos[]; };
layout(std430, binding = 6) writeonly buffer OutNormSSBO { vec4 out_norm[]; };
layout(std430, binding = 7) writeonly buffer OutTanSSBO  { vec4 out_tan[]; };
// tasks[i] = uvec4(baseVertex, vertCount, boneBaseInstance, vertOffset)
layout(std430, binding = 8) readonly buffer PreSkinTaskSSBO { uvec4 tasks[]; };

uniform uint uNumTasks;
uniform uint uTotalVerts;
uniform uint uBatchVertOffset;

void main()
{
    uint gid = gl_GlobalInvocationID.x + uBatchVertOffset;
    if (gid >= uTotalVerts) return;

    // Binary search task owning gid (tasks[i].w == vertOffset, ascending).
    uint lo = 0u;
    uint hi = uNumTasks;
    while (lo + 1u < hi)
    {
        uint mid = (lo + hi) >> 1u;
        if (tasks[mid].w <= gid) lo = mid;
        else hi = mid;
    }

    uvec4 t = tasks[lo];
    uint local_v = gid - t.w;
    if (local_v >= t.y) return;

    uint v = t.x + local_v;
    uint bone_base = t.z;

    vec4 w4 = in_weight[v];
    vec4 w = fract(w4);
    vec4 idx = clamp(floor(w4), vec4(0.0), vec4(109.0));
    float wsum = w.x + w.y + w.z + w.w;
    w *= (wsum > 1e-6) ? (1.0 / wsum) : 0.25;

    uint b1 = bone_base + uint(idx.x) * 3u;
    uint b2 = bone_base + uint(idx.y) * 3u;
    uint b3 = bone_base + uint(idx.z) * 3u;
    uint b4 = bone_base + uint(idx.w) * 3u;

    vec4 r0 = bone_rows[b1 + 0u] * w.x + bone_rows[b2 + 0u] * w.y + bone_rows[b3 + 0u] * w.z + bone_rows[b4 + 0u] * w.w;
    vec4 r1 = bone_rows[b1 + 1u] * w.x + bone_rows[b2 + 1u] * w.y + bone_rows[b3 + 1u] * w.z + bone_rows[b4 + 1u] * w.w;
    vec4 r2 = bone_rows[b1 + 2u] * w.x + bone_rows[b2 + 2u] * w.y + bone_rows[b3 + 2u] * w.z + bone_rows[b4 + 2u] * w.w;

    vec4 p_in = in_pos[v];
    vec3 p_out = r0.xyz * p_in.x + r1.xyz * p_in.y + r2.xyz * p_in.z + vec3(r0.w, r1.w, r2.w);
    out_pos[v] = vec4(p_out, p_in.w);

    vec4 n_in = in_norm[v];
    vec3 n_out = r0.xyz * n_in.x + r1.xyz * n_in.y + r2.xyz * n_in.z;
    float n_len = length(n_out);
    if (n_len > 1e-6) n_out *= (1.0 / n_len);
    out_norm[v] = vec4(n_out, n_in.w);

    vec4 t_in = in_tan[v];
    vec3 t_out = r0.xyz * t_in.x + r1.xyz * t_in.y + r2.xyz * t_in.z;
    float t_len = length(t_out);
    if (t_len > 1e-6) t_out *= (1.0 / t_len);
    out_tan[v] = vec4(t_out, t_in.w);
}
)GLSL";

    void cleanupPreSkinResources(bool exiting)
    {
        for (U32 i = 0u; i < kPreSkinRingFrames; ++i)
        {
            if (sPreSkinRingFences[i])
            {
                if (!exiting && glDeleteSync)
                {
                    glDeleteSync(sPreSkinRingFences[i]);
                }
                sPreSkinRingFences[i] = nullptr;
            }
        }
        if (!exiting)
        {
            if (sPreSkinTaskBuf && sPreSkinTaskMapped)
            {
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, sPreSkinTaskBuf);
                glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            }
            if (sPreSkinPosBuf)  { glDeleteBuffers(1, &sPreSkinPosBuf); }
            if (sPreSkinNormBuf) { glDeleteBuffers(1, &sPreSkinNormBuf); }
            if (sPreSkinTanBuf)  { glDeleteBuffers(1, &sPreSkinTanBuf); }
            if (sPreSkinTaskBuf) { glDeleteBuffers(1, &sPreSkinTaskBuf); }
            if (sPreSkinProg)    { glDeleteProgram(sPreSkinProg); }
        }
        sPreSkinTaskMapped = nullptr;
        sPreSkinRingSlot = 0u;
        sPreSkinPosBuf = sPreSkinNormBuf = sPreSkinTanBuf = sPreSkinTaskBuf = 0;
        sPreSkinProg = 0;
        sPreSkinLocNumTasks = -1;
        sPreSkinLocTotalVerts = -1;
        sPreSkinLocBatchOffset = -1;
        sPreSkinTaskCap = 0;
        sPreSkinInited = false;
        ++sPreSkinEpoch;
        if (sPreSkinEpoch == 0u)
        {
            sPreSkinEpoch = 1u;
        }
    }

    bool allocatePreSkinStorage(GLuint buf, GLsizeiptr bytes)
    {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, buf);
        glBufferStorage(GL_SHADER_STORAGE_BUFFER, bytes, nullptr, 0);
        return glGetError() == GL_NO_ERROR;
    }

    bool ensurePreSkinInit()
    {
        if (sPreSkinInited) return true;
        if (sPreSkinFailed) return false;
        if (!sRiggedMegaArena.initialized || !glDispatchCompute || !glMemoryBarrier
            || !glBindBufferBase || !glBufferStorage || !glNamedBufferSubData)
        {
            sPreSkinFailed = true;
            return false;
        }
        const U32 vram_mb = (gGLManager.mVRAM > 0u)
            ? gGLManager.mVRAM
            : (gGLManager.mVRAMDetected > 0 ? static_cast<U32>(gGLManager.mVRAMDetected) : 8192u);
        if (vram_mb < 5500u)
        {
            sPreSkinFailed = true;
            return false;
        }

        GLuint cs = glCreateShader(GL_COMPUTE_SHADER);
        if (!cs)
        {
            sPreSkinFailed = true;
            return false;
        }
        glShaderSource(cs, 1, &kPreSkinComputeSrc, nullptr);
        glCompileShader(cs);
        GLint ok = 0;
        glGetShaderiv(cs, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log_buf[1024]{};
            glGetShaderInfoLog(cs, sizeof(log_buf), nullptr, log_buf);
            LL_WARNS("RenderInit") << "Compute Pre-Skinning shader compile failed: " << log_buf << LL_ENDL;
            glDeleteShader(cs);
            sPreSkinFailed = true;
            return false;
        }
        sPreSkinProg = glCreateProgram();
        if (!sPreSkinProg)
        {
            glDeleteShader(cs);
            sPreSkinFailed = true;
            return false;
        }
        glAttachShader(sPreSkinProg, cs);
        glLinkProgram(sPreSkinProg);
        glDeleteShader(cs);
        glGetProgramiv(sPreSkinProg, GL_LINK_STATUS, &ok);
        if (!ok)
        {
            char log_buf[1024]{};
            glGetProgramInfoLog(sPreSkinProg, sizeof(log_buf), nullptr, log_buf);
            LL_WARNS("RenderInit") << "Compute Pre-Skinning program link failed: " << log_buf << LL_ENDL;
            cleanupPreSkinResources(false);
            sPreSkinFailed = true;
            return false;
        }
        sPreSkinLocNumTasks    = glGetUniformLocation(sPreSkinProg, "uNumTasks");
        sPreSkinLocTotalVerts  = glGetUniformLocation(sPreSkinProg, "uTotalVerts");
        sPreSkinLocBatchOffset = glGetUniformLocation(sPreSkinProg, "uBatchVertOffset");

        const GLsizeiptr vcap = static_cast<GLsizeiptr>(sRiggedMegaArena.vertCapacity);
        glGenBuffers(1, &sPreSkinPosBuf);
        glGenBuffers(1, &sPreSkinNormBuf);
        glGenBuffers(1, &sPreSkinTanBuf);
        glGenBuffers(1, &sPreSkinTaskBuf);
        if (!sPreSkinPosBuf || !sPreSkinNormBuf || !sPreSkinTanBuf || !sPreSkinTaskBuf)
        {
            cleanupPreSkinResources(false);
            sPreSkinFailed = true;
            return false;
        }

        // Drain any pre-existing GL error before testing immutable storage allocations (bounded against GL_CONTEXT_LOST).
        for (int err_i = 0; err_i < 64 && glGetError() != GL_NO_ERROR; ++err_i) {}

        const GLsizeiptr storage_bytes = vcap * 16;
        bool alloc_ok = allocatePreSkinStorage(sPreSkinPosBuf, storage_bytes)
            && allocatePreSkinStorage(sPreSkinNormBuf, storage_bytes)
            && allocatePreSkinStorage(sPreSkinTanBuf, storage_bytes);

        if (alloc_ok)
        {
            sPreSkinTaskCap = kMaxPreSkinTasksPerFrame;
            glBindBuffer(GL_SHADER_STORAGE_BUFFER, sPreSkinTaskBuf);
            if (glBufferStorage && glMapBufferRange)
            {
                const GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
                glBufferStorage(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(kPreSkinTaskRingBytes), nullptr, flags);
                sPreSkinTaskMapped = static_cast<U8*>(
                    glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(kPreSkinTaskRingBytes), flags));
            }
            if (!sPreSkinTaskMapped)
            {
                // Recreate mutable fallback buffer if persistent mapping failed (storage is immutable after glBufferStorage).
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
                glDeleteBuffers(1, &sPreSkinTaskBuf);
                sPreSkinTaskBuf = 0;
                glGenBuffers(1, &sPreSkinTaskBuf);
                if (sPreSkinTaskBuf)
                {
                    glBindBuffer(GL_SHADER_STORAGE_BUFFER, sPreSkinTaskBuf);
                    glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(sPreSkinTaskCap) * 16, nullptr, GL_STREAM_DRAW);
                }
            }
            alloc_ok = (sPreSkinTaskBuf != 0) && (glGetError() == GL_NO_ERROR);
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);

        if (!alloc_ok)
        {
            LL_WARNS("RenderInit") << "GPU Compute Pre-Skinning buffer allocation failed (GL_OUT_OF_MEMORY or driver error)" << LL_ENDL;
            cleanupPreSkinResources(false);
            sPreSkinFailed = true;
            return false;
        }

        sPreSkinInited = true;
        LL_INFOS("RenderInit") << "Initialized GPU Compute Pre-Skinning (" << sRiggedMegaArena.vertCapacity
            << " verts, " << ((vcap * 48) >> 20) << " MiB)" << LL_ENDL;
        return true;
    }

    inline MegaArena& getMegaArena(LLVertexBuffer::eMegaArenaKind kind)
    {
        return (kind == LLVertexBuffer::MEGA_STATIC) ? sStaticMegaArena : sRiggedMegaArena;
    }
    bool sAttribFormatReady = false;
    GLsizei sAttribBindingStrides[LLVertexBuffer::TYPE_MAX];

    struct PersistentRingFenceTracker
    {
        static constexpr U32 kRegionCount = 4u;
        GLsync mRegionFences[kRegionCount] = {};
        U32 mCurrentRegion = 0u;
        bool mRegionDirty = false;

        static void computeRegionSpan(size_t ring_base, size_t ring_end, size_t range_start, size_t range_len, U32& out_first, U32& out_last)
        {
            const size_t usable = ring_end - ring_base;
            if (usable == 0u || range_len == 0u)
            {
                out_first = 0u;
                out_last = 0u;
                return;
            }
            const size_t clamped_start = (range_start > ring_base) ? (range_start - ring_base) : 0u;
            const size_t last_off = llmin(range_start + range_len - 1u, ring_end - 1u);
            const size_t clamped_end = (last_off > ring_base) ? (last_off - ring_base) : 0u;
            out_first = llmin(static_cast<U32>((clamped_start * kRegionCount) / usable), kRegionCount - 1u);
            out_last = llmin(static_cast<U32>((clamped_end * kRegionCount) / usable), kRegionCount - 1u);
        }

        void waitAndClearRegion(U32 region)
        {
            GLsync& sync = mRegionFences[region];
            if (sync)
            {
                if (glClientWaitSync)
                {
                    GLenum res = glClientWaitSync(sync, GL_SYNC_FLUSH_COMMANDS_BIT, 0);
                    while (res == GL_TIMEOUT_EXPIRED)
                    {
                        res = glClientWaitSync(sync, 0, 1000000ull);
                    }
                }
                if (glDeleteSync)
                {
                    glDeleteSync(sync);
                }
                sync = nullptr;
            }
        }

        void lockRegion(U32 region)
        {
            if (!glFenceSync)
            {
                return;
            }
            GLsync& sync = mRegionFences[region];
            if (sync && glDeleteSync)
            {
                glDeleteSync(sync);
            }
            sync = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        }

        void beginWrite(size_t ring_base, size_t ring_end, size_t range_start, size_t range_len, bool wrapped)
        {
            U32 first_reg = 0u;
            U32 last_reg = 0u;
            computeRegionSpan(ring_base, ring_end, range_start, range_len, first_reg, last_reg);

            if (wrapped)
            {
                if (mRegionDirty)
                {
                    lockRegion(mCurrentRegion);
                    mRegionDirty = false;
                }
                for (U32 r = first_reg; r <= last_reg; ++r)
                {
                    waitAndClearRegion(r);
                }
                return;
            }

            if (last_reg > mCurrentRegion)
            {
                for (U32 r = mCurrentRegion + 1u; r <= last_reg; ++r)
                {
                    waitAndClearRegion(r);
                }
            }
        }

        void endWrite(size_t ring_base, size_t ring_end, size_t range_start, size_t range_len, bool wrapped)
        {
            U32 first_reg = 0u;
            U32 last_reg = 0u;
            computeRegionSpan(ring_base, ring_end, range_start, range_len, first_reg, last_reg);

            if (wrapped)
            {
                for (U32 r = first_reg; r < last_reg; ++r)
                {
                    lockRegion(r);
                }
                mCurrentRegion = last_reg;
                mRegionDirty = true;
                return;
            }

            if (last_reg > mCurrentRegion)
            {
                for (U32 r = mCurrentRegion; r < last_reg; ++r)
                {
                    lockRegion(r);
                }
                mCurrentRegion = last_reg;
            }
            mRegionDirty = true;
        }

        void cleanup(bool exiting)
        {
            for (U32 r = 0u; r < kRegionCount; ++r)
            {
                if (mRegionFences[r])
                {
                    if (!exiting && glDeleteSync)
                    {
                        glDeleteSync(mRegionFences[r]);
                    }
                    mRegionFences[r] = nullptr;
                }
            }
            mCurrentRegion = 0u;
            mRegionDirty = false;
        }
    };

    GLuint sSharedIndirectBO = 0;
    LLVertexBuffer::DrawElementsIndirectCommand* sSharedIndirectMapped = nullptr;
    bool sSharedIndirectPersistent = false;
    size_t sSharedIndirectCursor = 0;
    PersistentRingFenceTracker sSharedIndirectFences;
    constexpr size_t kSharedIndirectCapacity = 262144u; // ~5 MB persistent coherent MDI ring (~10+ frames in flight)
    constexpr GLsizeiptr kSharedIndirectBytes = static_cast<GLsizeiptr>(kSharedIndirectCapacity * sizeof(LLVertexBuffer::DrawElementsIndirectCommand));

    GLuint sBindlessDrawSSBO = 0;
    U8* sBindlessDrawMapped = nullptr;
    U32 sBindlessDrawAlign = 256u;
    constexpr size_t kBindlessDrawRingBytes = 4u * 1024u * 1024u; // 4 MB persistent coherent DrawData SSBO ring (~65K draws/wrap)
    constexpr size_t kBindlessDrawFirstOffset = 64u * sizeof(LLVertexBuffer::RiggedDrawData); // 4096 bytes (64 slots) permanently zeroed for fallback MDI draws
    size_t sBindlessDrawCursor = kBindlessDrawFirstOffset;
    bool sBindlessDrawZeroBound = false;
    PersistentRingFenceTracker sBindlessDrawFences;

    bool ensureBindlessDrawSSBO()
    {
        if (sBindlessDrawSSBO != 0)
        {
            return sBindlessDrawMapped != nullptr;
        }
        if (!gGLManager.mHasRiggedSSBO || !gGLManager.mHasBindlessTexture || !glBufferStorage || !glMapBufferRange || !glBindBufferRange)
        {
            return false;
        }
        GLint align = 256;
        glGetIntegerv(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT, &align);
        sBindlessDrawAlign = (align > 64) ? static_cast<U32>(align) : 64u;
        if (sBindlessDrawAlign < 256u)
        {
            sBindlessDrawAlign = 256u;
        }
        glGenBuffers(1, &sBindlessDrawSSBO);
        if (!sBindlessDrawSSBO)
        {
            return false;
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, sBindlessDrawSSBO);
        const GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
        glBufferStorage(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(kBindlessDrawRingBytes), nullptr, flags);
        sBindlessDrawMapped = static_cast<U8*>(glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(kBindlessDrawRingBytes), flags));
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
        if (!sBindlessDrawMapped)
        {
            glDeleteBuffers(1, &sBindlessDrawSSBO);
            sBindlessDrawSSBO = 0;
            return false;
        }
        memset(sBindlessDrawMapped, 0, kBindlessDrawFirstOffset);
        sBindlessDrawCursor = kBindlessDrawFirstOffset;
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 1, sBindlessDrawSSBO, 0, static_cast<GLsizeiptr>(kBindlessDrawFirstOffset));
        sBindlessDrawZeroBound = true;
        return true;
    }

    std::atomic<U64> sNextAttributeLayoutID{0};
    // Each rendering thread owns its VAO. New-VAO setup and unbind invalidate
    // this cache; binding a buffer for allocation/uploads must not update it.
    thread_local U64 sConfiguredAttributeLayoutID = 0;
    thread_local U32 sConfiguredAttributeBuffer = 0;
    thread_local U32 sConfiguredAttributeMask = 0;

    U64 nextAttributeLayoutID()
    {
        const U64 id = sNextAttributeLayoutID.fetch_add(1, std::memory_order_relaxed) + 1;
        llassert_always(id != 0);
        return id;
    }

    void ensureAttribFormatReady()
    {
        if (sAttribFormatReady) return;
        glVertexAttribFormat(LLVertexBuffer::TYPE_VERTEX,        3, GL_FLOAT,         GL_FALSE, 0);
        glVertexAttribFormat(LLVertexBuffer::TYPE_NORMAL,        3, GL_FLOAT,         GL_FALSE, 0);
        glVertexAttribFormat(LLVertexBuffer::TYPE_TEXCOORD0,     2, GL_FLOAT,         GL_FALSE, 0);
        glVertexAttribFormat(LLVertexBuffer::TYPE_TEXCOORD1,     2, GL_FLOAT,         GL_FALSE, 0);
        glVertexAttribFormat(LLVertexBuffer::TYPE_TEXCOORD2,     2, GL_FLOAT,         GL_FALSE, 0);
        glVertexAttribFormat(LLVertexBuffer::TYPE_TEXCOORD3,     2, GL_FLOAT,         GL_FALSE, 0);
        glVertexAttribFormat(LLVertexBuffer::TYPE_COLOR,         4, GL_UNSIGNED_BYTE, GL_TRUE,  0);
        glVertexAttribFormat(LLVertexBuffer::TYPE_EMISSIVE,      4, GL_UNSIGNED_BYTE, GL_TRUE,  0);
        glVertexAttribFormat(LLVertexBuffer::TYPE_TANGENT,       4, GL_FLOAT,         GL_FALSE, 0);
        glVertexAttribFormat(LLVertexBuffer::TYPE_WEIGHT,        1, GL_FLOAT,         GL_FALSE, 0);
        glVertexAttribFormat(LLVertexBuffer::TYPE_WEIGHT4,       4, GL_FLOAT,         GL_FALSE, 0);
        glVertexAttribFormat(LLVertexBuffer::TYPE_CLOTHWEIGHT,   4, GL_FLOAT,         GL_TRUE,  0);
        glVertexAttribIFormat(LLVertexBuffer::TYPE_JOINT,        4, GL_UNSIGNED_SHORT,          0);
        glVertexAttribIFormat(LLVertexBuffer::TYPE_TEXTURE_INDEX,1, GL_UNSIGNED_INT,            0);

        for (GLuint i = 0; i < LLVertexBuffer::TYPE_MAX; ++i)
        {
            glVertexAttribBinding(i, i);
            sAttribBindingStrides[i] = static_cast<GLsizei>(LLVertexBuffer::sTypeSize[i]);
        }
        sAttribBindingStrides[LLVertexBuffer::TYPE_TEXTURE_INDEX] = static_cast<GLsizei>(LLVertexBuffer::sTypeSize[LLVertexBuffer::TYPE_VERTEX]);
        sAttribFormatReady = true;
    }

    U32 computeMegaDirtyMask(
        U32 mask,
        LLVertexBuffer::eMegaArenaKind kind,
        GLuint arena_index_buf,
        bool want_emissive,
        bool use_preskinned,
        bool& out_is_current)
    {
        if (sBoundMegaArenaKind != kind || sMegaArenaPreSkinnedBound != use_preskinned)
        {
            sMegaArenaBoundMask = 0u;
            sMegaArenaEmissiveBound = false;
            sMegaArenaPreSkinnedBound = use_preskinned;
        }

        const bool attribs_ok = (sBoundMegaArenaKind == kind)
            && (sMegaArenaBoundMask != 0u)
            && ((sMegaArenaBoundMask & mask) == mask)
            && (sMegaArenaEmissiveBound == want_emissive)
            && (sMegaArenaPreSkinnedBound == use_preskinned);

        if (attribs_ok && LLVertexBuffer::sGLRenderIndices == arena_index_buf)
        {
            out_is_current = true;
            return 0u;
        }

        out_is_current = false;
        if (sMegaArenaBoundMask == 0u)
        {
            return mask;
        }

        U32 to_bind = mask & ~sMegaArenaBoundMask;
        if (sMegaArenaEmissiveBound != want_emissive)
        {
            to_bind |= LLVertexBuffer::MAP_COLOR;
        }
        return to_bind;
    }

    void bindMegaArenaAttrib(U32 loc, const MegaArena& arena, bool want_emissive, bool use_preskinned)
    {
        if (loc == LLVertexBuffer::TYPE_COLOR && want_emissive)
        {
            glBindVertexBuffer(LLVertexBuffer::TYPE_COLOR, arena.attrBuf[LLVertexBuffer::TYPE_EMISSIVE], 0, sAttribBindingStrides[LLVertexBuffer::TYPE_EMISSIVE]);
            return;
        }
        if (loc == LLVertexBuffer::TYPE_TEXTURE_INDEX)
        {
            const GLuint pos_buf = use_preskinned ? sPreSkinPosBuf : arena.attrBuf[LLVertexBuffer::TYPE_VERTEX];
            glBindVertexBuffer(LLVertexBuffer::TYPE_TEXTURE_INDEX, pos_buf, 12, sAttribBindingStrides[LLVertexBuffer::TYPE_VERTEX]);
            return;
        }

        GLuint buf = arena.attrBuf[loc];
        if (use_preskinned)
        {
            if (loc == LLVertexBuffer::TYPE_VERTEX)
            {
                buf = sPreSkinPosBuf;
            }
            else if (loc == LLVertexBuffer::TYPE_NORMAL)
            {
                buf = sPreSkinNormBuf;
            }
            else if (loc == LLVertexBuffer::TYPE_TANGENT)
            {
                buf = sPreSkinTanBuf;
            }
        }
        if (buf)
        {
            glBindVertexBuffer(loc, buf, 0, static_cast<GLsizei>(megaAttrStride(loc)));
        }
    }
}

bool LLVertexBuffer::isMegaArenaActive()
{
    return sRiggedMegaArena.initialized;
}

bool LLVertexBuffer::isStaticMegaArenaActive()
{
    return sStaticMegaArena.initialized;
}

bool LLVertexBuffer::isRiggedPreSkinSupported()
{
    return sRiggedMegaArena.initialized && !sPreSkinFailed && glDispatchCompute != nullptr;
}

bool LLVertexBuffer::isRiggedPreSkinActive()
{
    return sRiggedPreSkinActive && sPreSkinInited;
}

void LLVertexBuffer::setRiggedPreSkinActive(bool active)
{
    const bool next = active && sPreSkinInited;
    if (sRiggedPreSkinActive != next)
    {
        sRiggedPreSkinActive = next;
        if (sBoundMegaArenaKind == MEGA_RIGGED)
        {
            sMegaArenaBoundMask = 0u;
            sMegaArenaPreSkinnedBound = false;
        }
    }
}

U32 LLVertexBuffer::getPreSkinEpoch()
{
    return sPreSkinEpoch;
}

U32 LLVertexBuffer::getMaxPreSkinTasksPerFrame()
{
    return kMaxPreSkinTasksPerFrame;
}

bool LLVertexBuffer::dispatchRiggedPreSkinning(const PreSkinTask* tasks, U32 num_tasks, U32 total_verts)
{
    if (!tasks || num_tasks == 0u || total_verts == 0u)
    {
        setRiggedPreSkinActive(false);
        return false;
    }
    if (!ensurePreSkinInit())
    {
        setRiggedPreSkinActive(false);
        return false;
    }

    U32 dispatch_tasks = num_tasks;
    U32 dispatch_total_verts = total_verts;
    U32 active_slot = 0u;
    GLintptr task_byte_off = 0;
    size_t task_copy_bytes = 0u;
    if (sPreSkinTaskMapped)
    {
        if (dispatch_tasks > kMaxPreSkinTasksPerFrame)
        {
            LL_WARNS_ONCE("RenderInit") << "Pre-skin task count " << dispatch_tasks
                << " exceeded ring cap " << kMaxPreSkinTasksPerFrame << "; clamping." << LL_ENDL;
            dispatch_tasks = kMaxPreSkinTasksPerFrame;
            dispatch_total_verts = 0u;
            for (U32 i = 0u; i < dispatch_tasks; ++i)
            {
                dispatch_total_verts += tasks[i].vertCount;
            }
            if (dispatch_total_verts == 0u)
            {
                setRiggedPreSkinActive(false);
                return false;
            }
        }
        active_slot = sPreSkinRingSlot;
        sPreSkinRingSlot = (sPreSkinRingSlot + 1u) % kPreSkinRingFrames;
        if (sPreSkinRingFences[active_slot])
        {
            if (glClientWaitSync)
            {
                GLenum res = glClientWaitSync(sPreSkinRingFences[active_slot], GL_SYNC_FLUSH_COMMANDS_BIT, 0);
                while (res == GL_TIMEOUT_EXPIRED)
                {
                    res = glClientWaitSync(sPreSkinRingFences[active_slot], 0, 1000000ull);
                }
            }
            if (glDeleteSync)
            {
                glDeleteSync(sPreSkinRingFences[active_slot]);
            }
            sPreSkinRingFences[active_slot] = nullptr;
        }
        task_byte_off = static_cast<GLintptr>(static_cast<size_t>(active_slot) * kMaxPreSkinTasksPerFrame * sizeof(PreSkinTask));
        task_copy_bytes = static_cast<size_t>(dispatch_tasks) * sizeof(PreSkinTask);
        memcpy(sPreSkinTaskMapped + task_byte_off, tasks, task_copy_bytes);
    }
    else
    {
        if (dispatch_tasks > sPreSkinTaskCap)
        {
            sPreSkinTaskCap = llmax(dispatch_tasks, sPreSkinTaskCap * 2u);
        }
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, sPreSkinTaskBuf);
        glBufferData(GL_SHADER_STORAGE_BUFFER, static_cast<GLsizeiptr>(sPreSkinTaskCap) * 16, nullptr, GL_STREAM_DRAW);
        glBufferSubData(GL_SHADER_STORAGE_BUFFER, 0, static_cast<GLsizeiptr>(dispatch_tasks) * 16, tasks);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
    }

    glUseProgram(sPreSkinProg);
    LLGLSLShader::sCurBoundShader = 0;
    LLGLSLShader::sCurBoundShaderPtr = nullptr;

    glUniform1ui(sPreSkinLocNumTasks, dispatch_tasks);
    glUniform1ui(sPreSkinLocTotalVerts, dispatch_total_verts);

    // Binding 0 (AvatarBonePaletteSSBO) is already bound by LLVOAvatar::bindBoneSSBO().
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 1, sRiggedMegaArena.attrBuf[TYPE_VERTEX]);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 2, sRiggedMegaArena.attrBuf[TYPE_NORMAL]);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 3, sRiggedMegaArena.attrBuf[TYPE_TANGENT]);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 4, sRiggedMegaArena.attrBuf[TYPE_WEIGHT4]);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 5, sPreSkinPosBuf);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 6, sPreSkinNormBuf);
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 7, sPreSkinTanBuf);
    if (sPreSkinTaskMapped)
    {
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 8, sPreSkinTaskBuf, task_byte_off, static_cast<GLsizeiptr>(task_copy_bytes));
    }
    else
    {
        glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 8, sPreSkinTaskBuf);
    }

    // Chunk dispatches to <= 65535 workgroups (16.77M verts/batch) to stay within GL_MAX_COMPUTE_WORK_GROUP_COUNT.
    constexpr U32 kMaxGroupsPerBatch = 65535u;
    constexpr U32 kMaxVertsPerBatch = kMaxGroupsPerBatch * 256u;
    for (U32 offset = 0u; offset < dispatch_total_verts; offset += kMaxVertsPerBatch)
    {
        const U32 remain = dispatch_total_verts - offset;
        const U32 batch_verts = (remain < kMaxVertsPerBatch) ? remain : kMaxVertsPerBatch;
        const U32 groups = (batch_verts + 255u) >> 8u;
        glUniform1ui(sPreSkinLocBatchOffset, offset);
        glDispatchCompute(groups, 1u, 1u);
    }

    glMemoryBarrier(GL_VERTEX_ATTRIB_ARRAY_BARRIER_BIT);
    if (sPreSkinTaskMapped && glFenceSync)
    {
        sPreSkinRingFences[active_slot] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    }
    glUseProgram(0);
    sBindlessDrawZeroBound = false;
    resetBindlessDrawData();
    setRiggedPreSkinActive(true);
    return true;
}

void LLVertexBuffer::getMegaArenaStats(eMegaArenaKind kind, U32& usedVerts, U32& capVerts, U32& usedIndices, U32& capIndices, U64& failVerts, U64& failIndices)
{
    if (kind == MEGA_NONE)
    {
        usedVerts = capVerts = usedIndices = capIndices = 0u;
        failVerts = failIndices = 0ull;
        return;
    }
    const MegaArena& a = getMegaArena(kind);
    usedVerts = a.usedVerts;
    capVerts = a.vertCapacity;
    usedIndices = a.usedIndices;
    capIndices = a.indexCapacity;
    failVerts = a.failVerts;
    failIndices = a.failIndices;
}

namespace
{
    void invalidateMegaArenaBindCache(bool reset_preskin)
    {
        sBoundMegaArenaKind = LLVertexBuffer::MEGA_NONE;
        sMegaArenaBoundMask = 0u;
        sMegaArenaEmissiveBound = false;
        sMegaArenaPreSkinnedBound = false;
        if (reset_preskin && sPreSkinInited)
        {
            cleanupPreSkinResources(false);
            sPreSkinFailed = false;
        }
    }
}

void LLVertexBuffer::tickMegaArena(U32 frame_count)
{
    sRiggedMegaArena.tick(frame_count);
    sStaticMegaArena.tick(frame_count);
}

void LLVertexBuffer::trimMegaArena()
{
    sRiggedMegaArena.requestTrim();
    sStaticMegaArena.requestTrim();
}

U64 LLVertexBuffer::getArenaBytesAllocated()
{
    U64 total = sRiggedMegaArena.getBytesAllocated() + sStaticMegaArena.getBytesAllocated() + sBoneRingBytesAllocated;
    if (sSharedIndirectBO != 0)
    {
        total += static_cast<U64>(kSharedIndirectBytes);
    }
    if (sBindlessDrawSSBO != 0)
    {
        total += static_cast<U64>(kBindlessDrawRingBytes);
    }
    if (sPreSkinInited)
    {
        const U64 task_bytes = sPreSkinTaskMapped
            ? static_cast<U64>(kPreSkinTaskRingBytes)
            : static_cast<U64>(sPreSkinTaskCap) * 16u;
        total += static_cast<U64>(sRiggedMegaArena.vertCapacity) * 48u + task_bytes;
    }
    return total;
}

void LLVertexBuffer::setBoneRingBytesAllocated(U64 bytes)
{
    sBoneRingBytesAllocated = bytes;
}

void LLVertexBuffer::cleanupMegaArena()
{
    sBoundMegaArenaKind = MEGA_NONE;
    sMegaArenaBoundMask = 0u;
    sMegaArenaEmissiveBound = false;
    sMegaArenaPreSkinnedBound = false;
    sRiggedPreSkinActive = false;

    const bool exiting = LLApp::isExiting();
    cleanupPreSkinResources(exiting);
    sPreSkinFailed = false;
    sRiggedMegaArena.cleanup();
    sStaticMegaArena.cleanup();
    sSharedIndirectFences.cleanup(exiting);
    sBindlessDrawFences.cleanup(exiting);

    if (sSharedIndirectBO)
    {
        if (!exiting)
        {
            if (sSharedIndirectMapped)
            {
                glBindBuffer(GL_DRAW_INDIRECT_BUFFER, sSharedIndirectBO);
                glUnmapBuffer(GL_DRAW_INDIRECT_BUFFER);
                glBindBuffer(GL_DRAW_INDIRECT_BUFFER, 0);
            }
            glDeleteBuffers(1, &sSharedIndirectBO);
        }
        sSharedIndirectMapped = nullptr;
        sSharedIndirectBO = 0;
    }
    sSharedIndirectPersistent = false;
    sSharedIndirectCursor = 0;

    if (sBindlessDrawSSBO)
    {
        if (!exiting)
        {
            if (sBindlessDrawMapped)
            {
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, sBindlessDrawSSBO);
                glUnmapBuffer(GL_SHADER_STORAGE_BUFFER);
                glBindBuffer(GL_SHADER_STORAGE_BUFFER, 0);
            }
            glDeleteBuffers(1, &sBindlessDrawSSBO);
        }
        sBindlessDrawMapped = nullptr;
        sBindlessDrawSSBO = 0;
    }
    sBindlessDrawCursor = kBindlessDrawFirstOffset;
    sBindlessDrawZeroBound = false;
}

void LLVertexBuffer::resetBindlessDrawData()
{
    if (!gGLManager.mHasRiggedSSBO || !gGLManager.mHasBindlessTexture)
    {
        return;
    }
    if (!sBindlessDrawZeroBound && ensureBindlessDrawSSBO())
    {
        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 1, sBindlessDrawSSBO, 0, static_cast<GLsizeiptr>(kBindlessDrawFirstOffset));
        sBindlessDrawZeroBound = true;
    }
}

void LLVertexBuffer::submitBindlessMultiDrawIndirect(
    U32 mode,
    U32 idx_type,
    const DrawElementsIndirectCommand* cmds,
    const RiggedDrawData* draw_data,
    U32 count)
{
    if (!cmds || !draw_data || count == 0 || !ensureBindlessDrawSSBO())
    {
        return;
    }

    const size_t max_chunk_cmds = llmin((kBindlessDrawRingBytes - kBindlessDrawFirstOffset) / sizeof(RiggedDrawData), kSharedIndirectCapacity);
    U32 submitted = 0;
    while (submitted < count)
    {
        const U32 chunk = llmin(count - submitted, static_cast<U32>(max_chunk_cmds));
        const size_t raw_bytes = static_cast<size_t>(chunk) * sizeof(RiggedDrawData);
        const size_t aligned_bytes = (raw_bytes + sBindlessDrawAlign - 1u) & ~(static_cast<size_t>(sBindlessDrawAlign) - 1u);
        const bool wrapped = (sBindlessDrawCursor + aligned_bytes > kBindlessDrawRingBytes);
        if (wrapped)
        {
            sBindlessDrawCursor = kBindlessDrawFirstOffset;
        }
        const size_t byte_off = sBindlessDrawCursor;

        sBindlessDrawFences.beginWrite(kBindlessDrawFirstOffset, kBindlessDrawRingBytes, byte_off, aligned_bytes, wrapped);
        memcpy(sBindlessDrawMapped + byte_off, draw_data + submitted, raw_bytes);
        sBindlessDrawCursor += aligned_bytes;

        glBindBufferRange(GL_SHADER_STORAGE_BUFFER, 1, sBindlessDrawSSBO,
            static_cast<GLintptr>(byte_off), static_cast<GLsizeiptr>(raw_bytes));
        sBindlessDrawZeroBound = false;

        submitMultiDrawIndirect(mode, idx_type, cmds + submitted, chunk);
        sBindlessDrawFences.endWrite(kBindlessDrawFirstOffset, kBindlessDrawRingBytes, byte_off, aligned_bytes, wrapped);
        submitted += chunk;
    }
}

void LLVertexBuffer::submitMultiDrawIndirect(U32 mode, U32 idx_type, const DrawElementsIndirectCommand* cmds, U32 count)
{
    if (!cmds || count == 0)
    {
        return;
    }

    if (glMultiDrawElementsIndirect)
    {
        if (sSharedIndirectBO == 0)
        {
            glGenBuffers(1, &sSharedIndirectBO);
            glBindBuffer(GL_DRAW_INDIRECT_BUFFER, sSharedIndirectBO);
            if (glBufferStorage && glMapBufferRange)
            {
                const GLbitfield flags = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
                glBufferStorage(GL_DRAW_INDIRECT_BUFFER, kSharedIndirectBytes, nullptr, flags);
                sSharedIndirectMapped = static_cast<DrawElementsIndirectCommand*>(
                    glMapBufferRange(GL_DRAW_INDIRECT_BUFFER, 0, kSharedIndirectBytes, flags));
                sSharedIndirectPersistent = (sSharedIndirectMapped != nullptr);
            }
            if (!sSharedIndirectPersistent)
            {
                glBufferData(GL_DRAW_INDIRECT_BUFFER, kSharedIndirectBytes, nullptr, GL_STREAM_DRAW);
            }
            sSharedIndirectCursor = 0;
        }
        else
        {
            glBindBuffer(GL_DRAW_INDIRECT_BUFFER, sSharedIndirectBO);
        }

        const GLenum gl_mode = sGLMode[mode];
        U32 submitted = 0;
        while (submitted < count)
        {
            const U32 chunk = llmin(count - submitted, static_cast<U32>(kSharedIndirectCapacity));
            const bool wrapped = (sSharedIndirectCursor + chunk > kSharedIndirectCapacity);
            if (wrapped)
            {
                if (!sSharedIndirectPersistent)
                {
                    glBufferData(GL_DRAW_INDIRECT_BUFFER, kSharedIndirectBytes, nullptr, GL_STREAM_DRAW);
                }
                sSharedIndirectCursor = 0;
            }
            const size_t cmd_off = sSharedIndirectCursor;
            const GLintptr byte_off = static_cast<GLintptr>(cmd_off * sizeof(DrawElementsIndirectCommand));
            const size_t copy_bytes = static_cast<size_t>(chunk) * sizeof(DrawElementsIndirectCommand);
            if (sSharedIndirectPersistent)
            {
                sSharedIndirectFences.beginWrite(0u, kSharedIndirectCapacity, cmd_off, chunk, wrapped);
                memcpy(sSharedIndirectMapped + cmd_off, cmds + submitted, copy_bytes);
            }
            else
            {
                glBufferSubData(GL_DRAW_INDIRECT_BUFFER, byte_off, static_cast<GLsizeiptr>(copy_bytes), cmds + submitted);
            }
            glMultiDrawElementsIndirect(gl_mode, idx_type, reinterpret_cast<const void*>(byte_off), static_cast<GLsizei>(chunk), 0);
            if (sSharedIndirectPersistent)
            {
                sSharedIndirectFences.endWrite(0u, kSharedIndirectCapacity, cmd_off, chunk, wrapped);
            }
            sSharedIndirectCursor += chunk;
            submitted += chunk;
        }
        return;
    }

    const GLenum gl_mode = sGLMode[mode];
    const size_t idx_stride = (idx_type == GL_UNSIGNED_INT) ? 4u : 2u;
    if (glDrawElementsInstancedBaseVertexBaseInstance)
    {
        for (U32 k = 0; k < count; ++k)
        {
            const DrawElementsIndirectCommand& c = cmds[k];
            glDrawElementsInstancedBaseVertexBaseInstance(
                gl_mode,
                static_cast<GLsizei>(c.count),
                idx_type,
                reinterpret_cast<const GLvoid*>(static_cast<size_t>(c.firstIndex) * idx_stride),
                static_cast<GLsizei>(c.instanceCount),
                c.baseVertex,
                c.baseInstance);
        }
    }
    else
    {
        for (U32 k = 0; k < count; ++k)
        {
            const DrawElementsIndirectCommand& c = cmds[k];
            glDrawElements(gl_mode, static_cast<GLsizei>(c.count), idx_type,
                reinterpret_cast<const GLvoid*>(static_cast<size_t>(c.firstIndex) * idx_stride));
        }
    }
}

void LLVertexBuffer::bindMegaArenaForDraw(U32 data_mask, eMegaArenaKind kind)
{
    if (kind == MEGA_NONE) return;
    MegaArena& arena = getMegaArena(kind);
    if (!arena.initialized) return;
    LLRenderTarget::ensureBackbufferBound();
    bindDefaultVAO();
    ensureAttribFormatReady();

    U32 mask = data_mask & ((1u << TYPE_MAX) - 1u);
    const bool want_emissive = (mask & MAP_EMISSIVE) != 0u;
    if (want_emissive)
    {
        mask |= MAP_COLOR;
    }

    const bool use_preskinned = (kind == MEGA_RIGGED) && sRiggedPreSkinActive && sPreSkinInited;

    bool is_current = false;
    U32 to_bind = computeMegaDirtyMask(mask, kind, arena.indexBuf, want_emissive, use_preskinned, is_current);
    if (is_current)
    {
        return;
    }

    while (to_bind)
    {
        const U32 loc = bitScanForward(to_bind);
        to_bind &= (to_bind - 1u);
        bindMegaArenaAttrib(loc, arena, want_emissive, use_preskinned);
    }

    if (sGLRenderIndices != arena.indexBuf)
    {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, arena.indexBuf);
        sGLRenderIndices = arena.indexBuf;
    }

    sBoundMegaArenaKind = kind;
    sMegaArenaBoundMask |= mask;
    sMegaArenaEmissiveBound = want_emissive;
    sConfiguredAttributeLayoutID = 0;
    sConfiguredAttributeBuffer = 0;
    sConfiguredAttributeMask = 0;
}

// </FS:Beq>


//NOTE: each component must be AT LEAST 4 bytes in size to avoid a performance penalty on AMD hardware
const U32 LLVertexBuffer::sTypeSize[LLVertexBuffer::TYPE_MAX] =
{
    sizeof(LLVector4), // TYPE_VERTEX,
    sizeof(LLVector4), // TYPE_NORMAL,
    sizeof(LLVector2), // TYPE_TEXCOORD0,
    sizeof(LLVector2), // TYPE_TEXCOORD1,
    sizeof(LLVector2), // TYPE_TEXCOORD2,
    sizeof(LLVector2), // TYPE_TEXCOORD3,
    sizeof(LLColor4U), // TYPE_COLOR,
    sizeof(LLColor4U), // TYPE_EMISSIVE, only alpha is used currently
    sizeof(LLVector4), // TYPE_TANGENT,
    sizeof(F32),       // TYPE_WEIGHT,
    sizeof(LLVector4), // TYPE_WEIGHT4,
    sizeof(LLVector4), // TYPE_CLOTHWEIGHT,
    sizeof(U64),       // TYPE_JOINT,
    sizeof(LLVector4), // TYPE_TEXTURE_INDEX (actually exists as position.w), no extra data, but stride is 16 bytes
};

const U32 LLVertexBuffer::sGLMode[LLRender::NUM_MODES] =
{
    GL_TRIANGLES,
    GL_TRIANGLE_STRIP,
    GL_TRIANGLE_FAN,
    GL_POINTS,
    GL_LINES,
    GL_LINE_STRIP,
    GL_LINE_LOOP,
};

//static
void LLVertexBuffer::setupClientArrays(U32 data_mask)
{
    if (sLastMask != data_mask)
    {
        bindDefaultVAO();
        for (U32 i = 0; i < TYPE_MAX; ++i)
        {
            S32 loc = i;

            U32 mask = 1 << i;

            if (sLastMask & (1 << i))
            { //was enabled
                if (!(data_mask & mask))
                { //needs to be disabled
                    glDisableVertexAttribArray(loc);
                }
            }
            else
            {   //was disabled
                if (data_mask & mask)
                { //needs to be enabled
                    glEnableVertexAttribArray(loc);
                }
            }
        }
    }

    sLastMask = data_mask;
}

//static
void LLVertexBuffer::drawArrays(U32 mode, const std::vector<LLVector3>& pos)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;
    gGL.begin(mode);
    for (auto& v : pos)
    {
        gGL.vertex3fv(v.mV);
    }
    gGL.end();
    gGL.flush();
}

//static
void LLVertexBuffer::drawElements(U32 mode, const LLVector4a* pos, const LLVector2* tc, U32 num_indices, const U16* indicesp)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;
    llassert(LLGLSLShader::sCurBoundShaderPtr != nullptr);

    // <FS:Beq> FIRE-29679 trap empty calls that cause crashes when rezzing in OpenSim.
    if(pos == nullptr || indicesp == nullptr )
    {
        LL_WARNS() << "Called drawElements with null pos or null indices" << LL_ENDL;
        return;
    }
    // </FS:Beq>

    // <FS:Ansariel> Crash fix due to invalid calls to drawElements by Drake Arconis
    if (num_indices == 0)
    {
        LL_WARNS() << "Called drawElements with 0 indices" << LL_ENDL;
        return;
    }
    // </FS:Ansariel>

    STOP_GLERROR;

    gGL.syncMatrices();

    unbind();

    gGL.begin(mode);

    if (tc != nullptr)
    {
        for (U32 i = 0; i < num_indices; ++i)
        {
            U16 idx = indicesp[i];
            gGL.texCoord2fv(tc[idx].mV);
            gGL.vertex3fv(pos[idx].getF32ptr());
        }
    }
    else
    {
        for (U32 i = 0; i < num_indices; ++i)
        {
            U16 idx = indicesp[i];
            gGL.vertex3fv(pos[idx].getF32ptr());
        }
    }
    gGL.end();
    gGL.flush();
}

bool LLVertexBuffer::validateRange(U32 start, U32 end, U32 count, U32 indices_offset) const
{
    if (!gDebugGL)
    {
        return true;
    }

    llassert(start < mNumVerts);
    llassert(end < mNumVerts);

    if (start >= mNumVerts ||
        end >= mNumVerts)
    {
        LL_ERRS() << "Bad vertex buffer draw range: [" << start << ", " << end << "] vs " << mNumVerts << LL_ENDL;
    }

    if (indices_offset >= mNumIndices ||
        indices_offset + count > mNumIndices)
    {
        LL_ERRS() << "Bad index buffer draw range: [" << indices_offset << ", " << indices_offset+count << "]" << LL_ENDL;
    }

    return true;
}

#if LL_PROFILER_ENABLE_RENDER_DOC
void LLVertexBuffer::setLabel(const char* label) {
    LL_LABEL_OBJECT_GL(GL_BUFFER, mGLBuffer, strlen(label), label);
}
#endif

void LLVertexBuffer::clone(LLVertexBuffer& target) const
{
    // <FS:Beq> A same-sized clone can still change attribute offsets.
    const bool layout_changed = target.mTypeMask != mTypeMask;
    // </FS:Beq>
    target.mTypeMask = mTypeMask;
    target.mIndicesType = mIndicesType;
    target.mIndicesStride = mIndicesStride;
    // <FS:Beq> Recalculate offsets even when the allocation size stays the same.
    // if (target.getNumVerts() != getNumVerts() ||
    //     target.getNumIndices() != getNumIndices())
    if (layout_changed)
    {
        target.mAttributeLayoutID = nextAttributeLayoutID();
    }
    if (layout_changed || target.getNumVerts() != getNumVerts() ||
        target.getNumIndices() != getNumIndices())
    // </FS:Beq>
    {
        target.allocateBuffer(getNumVerts(), getNumIndices());
    }
}

void LLVertexBuffer::drawRange(U32 mode, U32 start, U32 end, U32 count, U32 indices_offset) const
{
    llassert(validateRange(start, end, count, indices_offset));
    llassert(mMegaArenaKind != MEGA_NONE || mGLBuffer == sConfiguredAttributeBuffer || mGLBuffer == sGLRenderBuffer);
    llassert(mMegaArenaKind != MEGA_NONE || mGLIndices == sGLRenderIndices);
    gGL.syncMatrices();
    STOP_GLERROR;
    drawRangeFast(mode, start, end, count, indices_offset);
    STOP_GLERROR;
}

void LLVertexBuffer::drawRangeFast(U32 mode, U32 start, U32 end, U32 count, U32 indices_offset) const
{
    const bool use_ssbo_bi = gGLManager.mHasRiggedSSBO
        && LLGLSLShader::sCurBoundShaderPtr
        && ((LLGLSLShader::sCurBoundShaderPtr->mAttributeMask & (MAP_WEIGHT4 | MAP_JOINT)) == MAP_WEIGHT4);
    if ((mMegaArenaKind != MEGA_NONE || use_ssbo_bi) && glDrawElementsInstancedBaseVertexBaseInstance)
    {
        glDrawElementsInstancedBaseVertexBaseInstance(
            sGLMode[mode],
            static_cast<GLsizei>(count),
            mIndicesType,
            reinterpret_cast<const GLvoid*>((static_cast<size_t>(mMegaFirstIndex) + indices_offset) * static_cast<size_t>(mIndicesStride)),
            1,
            mMegaBaseVertex,
            use_ssbo_bi ? sCurrentBoneBaseInstance : 0u);
    }
    else
    {
        glDrawRangeElements(sGLMode[mode], start, end, count, mIndicesType,
            (GLvoid*)(indices_offset * (size_t)mIndicesStride));
    }
}


void LLVertexBuffer::draw(U32 mode, U32 count, U32 indices_offset) const
{
    if (mNumVerts == 0 || count == 0)
    {
        return;
    }
    drawRange(mode, 0, mNumVerts - 1, count, indices_offset);
}


void LLVertexBuffer::drawArrays(U32 mode, U32 first, U32 count) const
{
    llassert(first + count <= mNumVerts);
    llassert(mGLBuffer == sConfiguredAttributeBuffer || mGLBuffer == sGLRenderBuffer);
    llassert(mGLIndices == sGLRenderIndices);

    gGL.syncMatrices();
    STOP_GLERROR;
    glDrawArrays(sGLMode[mode], first, count);
    STOP_GLERROR;
}

//static
void LLVertexBuffer::initClass(LLWindow* window)
{
    llassert(sVBOPool == nullptr);

#if LL_DARWIN || LL_ARM64
    if (gGLManager.mIsApple)
    {
        LL_INFOS() << "VBO Pooling Disabled" << LL_ENDL;
        sVBOPool = new LLAppleVBOPool();
    }
    else
#endif
    {
        LL_INFOS() << "VBO Pooling Enabled" << LL_ENDL;
        sVBOPool = new LLDefaultVBOPool();
    }
}

//static
void LLVertexBuffer::unbind()
{
    STOP_GLERROR;
    bindDefaultVAO();
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    STOP_GLERROR;
    sGLRenderBuffer = 0;
    sGLRenderIndices = 0;
    invalidateAttributeSetup(); // </FS:Beq> Unbind invalidates the configured layout.
}

//static
void LLVertexBuffer::setDefaultVAO(U32 vao)
{
    sDefaultVAO = vao;
    sBoundVAO = vao;
}

//static
void LLVertexBuffer::bindDefaultVAO()
{
    if (sBoundVAO != sDefaultVAO && sDefaultVAO != 0)
    {
        glBindVertexArray(sDefaultVAO);
        sBoundVAO = sDefaultVAO;
        sGLRenderIndices = 0;
    }
}

// <FS:Beq> Invalidate cached attribute pointers without changing GL state.
//static
void LLVertexBuffer::invalidateAttributeSetup()
{
    sConfiguredAttributeLayoutID = 0;
    sConfiguredAttributeBuffer = 0;
    sConfiguredAttributeMask = 0;
    sBoundMegaArenaKind = MEGA_NONE;
    sMegaArenaBoundMask = 0u;
    sMegaArenaEmissiveBound = false;
}
// </FS:Beq>

//static
void LLVertexBuffer::cleanupClass()
{
    unbind();
    cleanupMegaArena();

    delete sVBOPool;
    sVBOPool = nullptr;
}

//----------------------------------------------------------------------------

LLVertexBuffer::LLVertexBuffer(U32 typemask)
:   LLRefCount(),
    // <FS:Beq> A recycled GL name is not a unique layout identity.
    // mTypeMask(typemask)
    mTypeMask(typemask),
    mAttributeLayoutID(nextAttributeLayoutID())
    // </FS:Beq>
{
    //zero out offsets
    for (U32 i = 0; i < TYPE_MAX; i++)
    {
        mOffsets[i] = 0;
    }
}

// list of mapped buffers
// NOTE: must not be LLPointer<LLVertexBuffer> to avoid breaking non-ref-counted LLVertexBuffer instances
static std::vector<LLVertexBuffer*> sMappedBuffers;

static void eraseFromMappedBuffers(LLVertexBuffer* vb)
{
    auto it = std::find(sMappedBuffers.begin(), sMappedBuffers.end(), vb);
    if (it != sMappedBuffers.end())
    {
        *it = sMappedBuffers.back();
        sMappedBuffers.pop_back();
    }
}

//static
void LLVertexBuffer::flushBuffers()
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;
    // must only be called from main thread
    for (auto& buffer : sMappedBuffers)
    {
        buffer->_unmapBuffer();
        buffer->mMapped = false;
    }

    sMappedBuffers.resize(0);
}

//static
U32 LLVertexBuffer::calcOffsets(const U32& typemask, U32* offsets, U32 num_vertices)
{
    U32 offset = 0;
    for (U32 i = 0; i < TYPE_TEXTURE_INDEX; i++)
    {
        U32 mask = 1u << i;
        if ((typemask & mask) && LLVertexBuffer::sTypeSize[i])
        {
            if (offsets)
            {
                offsets[i] = offset;
            }
            offset += LLVertexBuffer::sTypeSize[i] * num_vertices;
            offset = (offset + 0xFu) & ~0xFu;
        }
    }

    if (offsets)
    {
        offsets[TYPE_TEXTURE_INDEX] = offsets[TYPE_VERTEX] + 12;
    }

    return offset;
}

//static
U32 LLVertexBuffer::calcVertexSize(const U32& typemask)
{
    U32 size = 0;
    for (U32 i = 0; i < TYPE_TEXTURE_INDEX; i++)
    {
        U32 mask = 1<<i;
        if (typemask & mask)
        {
            size += LLVertexBuffer::sTypeSize[i];
        }
    }

    return size;
}

// protected, use unref()
//virtual
LLVertexBuffer::~LLVertexBuffer()
{
    if (mMapped)
    { // Remove only this buffer from sMappedBuffers without flushing unrelated mapped buffers
        mMapped = false;
        eraseFromMappedBuffers(this);
    }

    destroyGLBuffer();
    destroyGLIndices();

    if (mMappedData)
    {
        LL_ERRS() << "Failed to clear vertex buffer's vertices" << LL_ENDL;
    }
    if (mMappedIndexData)
    {
        LL_ERRS() << "Failed to clear vertex buffer's indices" << LL_ENDL;
    }
};

//----------------------------------------------------------------------------

void LLVertexBuffer::genBuffer(U32 size)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;
    llassert(sVBOPool);

    if (sVBOPool)
    {
        llassert(mSize == 0);
        llassert(mGLBuffer == 0);
        llassert(mMappedData == nullptr);

        mSize = size;
        sVBOPool->allocate(GL_ARRAY_BUFFER, mSize, mGLBuffer, mMappedData);
        mAttributeLayoutID = nextAttributeLayoutID(); // </FS:Beq> New/replaced vertex storage.
    }
}

void LLVertexBuffer::genIndices(U32 size)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;
    llassert(sVBOPool);

    if (sVBOPool)
    {
        llassert(mIndicesSize == 0);
        llassert(mGLIndices == 0);
        llassert(mMappedIndexData == nullptr);
        mIndicesSize = size;
        sVBOPool->allocate(GL_ELEMENT_ARRAY_BUFFER, mIndicesSize, mGLIndices, mMappedIndexData);
    }
}

bool LLVertexBuffer::createGLBuffer(U32 size)
{
    if (mGLBuffer || mMappedData)
    {
        destroyGLBuffer();
    }

    if (size == 0)
    {
        return true;
    }

    bool success = true;

    genBuffer(size);

    if (!mMappedData)
    {
        success = false;
    }
    return success;
}

bool LLVertexBuffer::createGLIndices(U32 size)
{
    if (mGLIndices)
    {
        destroyGLIndices();
    }

    if (size == 0)
    {
        return true;
    }

    bool success = true;

    genIndices(size);

    if (!mMappedIndexData)
    {
        success = false;
    }
    return success;
}

void LLVertexBuffer::destroyGLBuffer()
{
    if (mMegaArenaKind != MEGA_NONE)
    {
        getMegaArena(mMegaArenaKind).deferFree(mMegaBaseVertex, mNumVerts, mMegaFirstIndex, mNumIndices);
        mMegaArenaKind = MEGA_NONE;
        mMegaBaseVertex = 0;
        mMegaFirstIndex = 0;
        if (mMappedData)
        {
            ll_aligned_free_16(mMappedData);
            mMappedData = nullptr;
        }
        if (mMappedIndexData)
        {
            ll_aligned_free_16(mMappedIndexData);
            mMappedIndexData = nullptr;
        }
        mSize = 0;
        mIndicesSize = 0;
        return;
    }
    if (mGLBuffer || mMappedData)
    {
        LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;
        // <FS:Beq> Port secondlife/viewer#6576 (i-doll); keep separate from layout tracking.
        // The pool hands this name straight to the next buffer of the same size, which
        // would then skip binding and setupVertexBuffer() and draw with our attribute offsets.
        if (mGLBuffer && mGLBuffer == sGLRenderBuffer)
        {
            sGLRenderBuffer = 0;
        }
        // </FS:Beq>
        // <FS:Beq> Retire the configured layout independently of the upload binding.
        if (sConfiguredAttributeLayoutID == mAttributeLayoutID)
        {
            invalidateAttributeSetup();
        }
        // </FS:Beq>
        //llassert(sVBOPool);
        if (sVBOPool)
        {
            sVBOPool->free(GL_ARRAY_BUFFER, mSize, mGLBuffer, mMappedData);
        }

        mSize = 0;
        mGLBuffer = 0;
        mMappedData = nullptr;
    }
}

void LLVertexBuffer::destroyGLIndices()
{
    if (mMegaArenaKind != MEGA_NONE)
    {
        if (mMappedIndexData)
        {
            ll_aligned_free_16(mMappedIndexData);
            mMappedIndexData = nullptr;
        }
        mIndicesSize = 0;
        return;
    }
    if (mGLIndices || mMappedIndexData)
    {
        LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;
        // <FS:Beq> Port secondlife/viewer#6576 (i-doll); keep separate from layout tracking.
        // Same for indices: the next owner of this name must bind it.
        if (mGLIndices && mGLIndices == sGLRenderIndices)
        {
            sGLRenderIndices = 0;
        }
        // </FS:Beq>
        //llassert(sVBOPool);
        if (sVBOPool)
        {
            sVBOPool->free(GL_ELEMENT_ARRAY_BUFFER, mIndicesSize, mGLIndices, mMappedIndexData);
        }

        mIndicesSize = 0;
        mGLIndices = 0;
        mMappedIndexData = nullptr;
    }
}

bool LLVertexBuffer::updateNumVerts(U32 nverts)
{
    llassert(nverts >= 0);

    bool success = true;

    U32 needed_size = calcOffsets(mTypeMask, mOffsets, nverts);

    if (needed_size != mSize)
    {
        success &= createGLBuffer(needed_size);
    }
    // <FS:Beq> Vertex-count changes can move offsets without replacing storage.
    else if (nverts != mNumVerts)
    {
        mAttributeLayoutID = nextAttributeLayoutID();
    }
    // </FS:Beq>

    llassert(mSize == needed_size);
    mNumVerts = nverts;
    return success;
}

bool LLVertexBuffer::updateNumIndices(U32 nindices)
{
    llassert(nindices >= 0);

    bool success = true;

    U32 needed_size = sizeof(U16) * nindices;

    if (needed_size != mIndicesSize)
    {
        success &= createGLIndices(needed_size);
    }

    llassert(mIndicesSize == needed_size);
    mNumIndices = nindices;
    return success;
}

bool LLVertexBuffer::allocateBuffer(U32 nverts, U32 nindices)
{
    if (nverts < 0 || nindices < 0)
    {
        LL_ERRS() << "Bad vertex buffer allocation: " << nverts << " : " << nindices << LL_ENDL;
    }

    if (mWantMegaArenaKind != MEGA_NONE
        && nverts > 0 && nverts <= 65535u && nindices > 0
        && ((mTypeMask & ((1u << TYPE_MAX) - 1u)) & ~((mWantMegaArenaKind == MEGA_STATIC) ? kStaticMegaSupportedMask : kMegaSupportedMask)) == 0u)
    {
        if (mMegaArenaKind != MEGA_NONE)
        {
            destroyGLBuffer();
        }
        S32 base_vert = 0;
        U32 first_idx = 0;
        if (getMegaArena(mWantMegaArenaKind).allocate(nverts, nindices, base_vert, first_idx))
        {
            if (mGLBuffer || mMappedData)
            {
                destroyGLBuffer();
            }
            if (mGLIndices || mMappedIndexData)
            {
                destroyGLIndices();
            }
            mMegaArenaKind = mWantMegaArenaKind;
            mMegaBaseVertex = base_vert;
            mMegaFirstIndex = first_idx;
            mNumVerts = nverts;
            mNumIndices = nindices;
            mIndicesStride = 2;
            mIndicesType = GL_UNSIGNED_SHORT;
            mSize = calcOffsets(mTypeMask, mOffsets, nverts);
            mIndicesSize = sizeof(U16) * nindices;
            mMappedData = static_cast<U8*>(ll_aligned_malloc_16(mSize));
            mMappedIndexData = static_cast<U8*>(ll_aligned_malloc_16(mIndicesSize));
            if (mMappedData)
            {
                memset(mMappedData, 0, mSize);
            }
            if (mMappedIndexData)
            {
                memset(mMappedIndexData, 0, mIndicesSize);
            }
            return (mMappedData != nullptr && mMappedIndexData != nullptr);
        }
    }

    if (mMegaArenaKind != MEGA_NONE)
    {
        destroyGLBuffer();
    }

    bool success = true;

    success &= updateNumVerts(nverts);
    success &= updateNumIndices(nindices);

    return success;
}

//----------------------------------------------------------------------------

// if no gap between region and given range exists, expand region to cover given range and return true
// otherwise return false
bool expand_region(LLVertexBuffer::MappedRegion& region, U32 start, U32 end)
{

    if (end < region.mStart ||
        start > region.mEnd)
    { //gap exists, do not merge
        return false;
    }

    region.mStart = llmin(region.mStart, start);
    region.mEnd = llmax(region.mEnd, end);

    return true;
}


static void recordMappedRegion(std::vector<LLVertexBuffer::MappedRegion>& regions, U32 start, U32 end)
{
    for (LLVertexBuffer::MappedRegion& region : regions)
    {
        if (expand_region(region, start, end))
        {
            return;
        }
    }
    regions.push_back({ start, end });
}

// Map for data access
U8* LLVertexBuffer::mapVertexBuffer(LLVertexBuffer::AttributeType type, U32 index, S32 count)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;
    _mapBuffer();
    if (mMegaArenaKind != MEGA_NONE && !mMappedData && mSize > 0)
    {
        mMappedData = static_cast<U8*>(ll_aligned_malloc_16(mSize));
    }

    if (count == -1)
    {
        count = (index < mNumVerts) ? static_cast<S32>(mNumVerts - index) : 0;
    }

#if LL_DARWIN || LL_ARM64
    // Region tracking not needed on apple silicon - it recreates entire buffer
    // While mIsApple can be encountered under windows, this is a
    // macOS OpenGL behavior workaround. LL_ARM64 check might be not needed
    if (!gGLManager.mIsApple)
#endif
    {
        if (count > 0 && sTypeSize[type] > 0)
        {
            const U32 start = mOffsets[type] + sTypeSize[type] * index;
            const U32 end = start + sTypeSize[type] * static_cast<U32>(count) - 1u;
            recordMappedRegion(mMappedVertexRegions, start, end);
        }
    }
    return mMappedData ? (mMappedData + mOffsets[type] + sTypeSize[type] * index) : nullptr;
}


U8* LLVertexBuffer::mapIndexBuffer(U32 index, S32 count)
{
    LL_PROFILE_ZONE_SCOPED_CATEGORY_VERTEX;
    _mapBuffer();
    if (mMegaArenaKind != MEGA_NONE && !mMappedIndexData && mIndicesSize > 0)
    {
        mMappedIndexData = static_cast<U8*>(ll_aligned_malloc_16(mIndicesSize));
    }

    if (count == -1)
    {
        count = (index < mNumIndices) ? static_cast<S32>(mNumIndices - index) : 0;
    }

#if LL_DARWIN || LL_ARM64
    if (!gGLManager.mIsApple)
#endif
    {
        if (count > 0)
        {
            const U32 start = sizeof(U16) * index;
            const U32 end = start + sizeof(U16) * static_cast<U32>(count) - 1u;
            recordMappedRegion(mMappedIndexRegions, start, end);
        }
    }

    return mMappedIndexData ? (mMappedIndexData + sizeof(U16) * index) : nullptr;
}

// flush the given byte range
//  target -- "target" parameter for glBufferSubData
//  start -- first byte to copy
//  end -- last byte to copy (NOT last byte + 1)
//  data -- data to be flushed
//  dst -- mMappedData or mMappedIndexData
void LLVertexBuffer::flush_vbo(GLenum target, U32 start, U32 end, const void* data, U8* dst)
{
#if LL_DARWIN || LL_ARM64
    if (gGLManager.mIsApple)
    {
        if (end >= start && data && dst)
        {
            // on OS X, flush_vbo doesn't actually write to the GL buffer, so be sure to call
            // _mapBuffer to tag the buffer for flushing to GL
            _mapBuffer();
            LL_PROFILE_ZONE_NAMED_CATEGORY_VERTEX("vb memcpy");
            STOP_GLERROR;
            // copy into mapped buffer
            memcpy(dst + start, data, static_cast<size_t>(end - start) + 1u);
        }
    }
    else
#endif
    {
        if (mMegaArenaKind != MEGA_NONE)
        {
            MegaArena& arena = getMegaArena(mMegaArenaKind);
            if (end >= start && data)
            {
                const U32 byte_len = end - start + 1u;
                if (target == GL_ELEMENT_ARRAY_BUFFER)
                {
                    if (mMappedIndexData && end < mIndicesSize)
                    {
                        memcpy(mMappedIndexData + start, data, byte_len);
                    }
                    if (arena.indexBuf)
                    {
                        glNamedBufferSubData(
                            arena.indexBuf,
                            static_cast<GLintptr>(mMegaFirstIndex) * 2 + static_cast<GLintptr>(start),
                            static_cast<GLsizeiptr>(byte_len),
                            data);
                    }
                }
                else
                {
                    if (mMappedData && end < mSize)
                    {
                        memcpy(mMappedData + start, data, byte_len);
                    }
                    uploadMegaAttrOverlap(
                        arena,
                        mTypeMask,
                        mOffsets,
                        mNumVerts,
                        mMegaBaseVertex,
                        start,
                        end,
                        static_cast<const U8*>(data));
                    if (mMegaArenaKind == MEGA_RIGGED)
                    {
                        invalidatePreSkin();
                    }
                }
            }
            return;
        }

        const GLuint dsa_buf = (target == GL_ARRAY_BUFFER) ? mGLBuffer : mGLIndices;
        const bool use_dsa = (glNamedBufferSubData != nullptr && dsa_buf != 0);
        if (!use_dsa)
        {
            llassert(target == GL_ARRAY_BUFFER ? sGLRenderBuffer == mGLBuffer : sGLRenderIndices == mGLIndices);
        }

        // skip mapped data and stream to GPU via glNamedBufferSubData (DSA) or glBufferSubData
        if (end >= start && data)
        {
            LL_PROFILE_ZONE_NAMED_CATEGORY_VERTEX("glBufferSubData");
            LL_PROFILE_ZONE_NUM(start);
            LL_PROFILE_ZONE_NUM(end);
            LL_PROFILE_ZONE_NUM(end - start);

            constexpr U32 block_size = 65536u;
            const U64 total_bytes = static_cast<U64>(end) - static_cast<U64>(start) + 1ull;

            for (U64 written = 0; written < total_bytes; )
            {
                const U32 chunk_size = static_cast<U32>(llmin(static_cast<U64>(block_size), total_bytes - written));
                const GLintptr offset = static_cast<GLintptr>(static_cast<U64>(start) + written);
                const U8* src = static_cast<const U8*>(data) + written;
                if (use_dsa)
                {
                    glNamedBufferSubData(dsa_buf, offset, static_cast<GLsizeiptr>(chunk_size), src);
                }
                else
                {
                    glBufferSubData(target, offset, static_cast<GLsizeiptr>(chunk_size), src);
                }
                written += chunk_size;
            }
        }
    }
}

void LLVertexBuffer::unmapBuffer()
{
    flushBuffers();
}

void LLVertexBuffer::_mapBuffer()
{
    if (!mMapped)
    {
        mMapped = true;
        sMappedBuffers.push_back(this);
    }
}

#if LL_DARWIN || LL_ARM64
void LLVertexBuffer::unmapBufferApple()
{
    STOP_GLERROR;
    if (mMappedData)
    {
        if (mGLBuffer)
        {
            delete_buffers(1, &mGLBuffer);
        }
        mGLBuffer = gen_buffer();
        mAttributeLayoutID = nextAttributeLayoutID(); // </FS:Beq> Apple uploads replace the GL object.
        glBindBuffer(GL_ARRAY_BUFFER, mGLBuffer);
        sGLRenderBuffer = mGLBuffer;
        glBufferData(GL_ARRAY_BUFFER, mSize, mMappedData, GL_STATIC_DRAW);
    }
    else if (mGLBuffer != sGLRenderBuffer)
    {
        glBindBuffer(GL_ARRAY_BUFFER, mGLBuffer);
        sGLRenderBuffer = mGLBuffer;
    }
    STOP_GLERROR;

    if (mMappedIndexData)
    {
        if (mGLIndices)
        {
            delete_buffers(1, &mGLIndices);
        }

        mGLIndices = gen_buffer();
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mGLIndices);
        sGLRenderIndices = mGLIndices;

        glBufferData(GL_ELEMENT_ARRAY_BUFFER, mIndicesSize, mMappedIndexData, GL_STATIC_DRAW);
    }
    else if (mGLIndices != sGLRenderIndices)
    {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mGLIndices);
        sGLRenderIndices = mGLIndices;
    }
    STOP_GLERROR;
}
#endif // LL_DARWIN || LL_ARM64

void LLVertexBuffer::unmapMegaArenaBuffers()
{
    MegaArena& arena = getMegaArena(mMegaArenaKind);
    if (!mMappedVertexRegions.empty())
    {
        if (mMappedData)
        {
            for (const MappedRegion& region : mMappedVertexRegions)
            {
                if (region.mEnd < region.mStart)
                {
                    continue;
                }
                uploadMegaAttrOverlap(
                    arena,
                    mTypeMask,
                    mOffsets,
                    mNumVerts,
                    mMegaBaseVertex,
                    region.mStart,
                    region.mEnd,
                    mMappedData + region.mStart);
                if (mMegaArenaKind == MEGA_RIGGED)
                {
                    invalidatePreSkin();
                }
            }
        }
        mMappedVertexRegions.clear();
    }

    if (!mMappedIndexRegions.empty())
    {
        if (mMappedIndexData && arena.indexBuf)
        {
            for (const MappedRegion& region : mMappedIndexRegions)
            {
                if (region.mEnd < region.mStart)
                {
                    continue;
                }
                const U32 sub_len = region.mEnd - region.mStart + 1u;
                glNamedBufferSubData(
                    arena.indexBuf,
                    static_cast<GLintptr>(mMegaFirstIndex) * 2 + static_cast<GLintptr>(region.mStart),
                    static_cast<GLsizeiptr>(sub_len),
                    mMappedIndexData + region.mStart);
            }
        }
        mMappedIndexRegions.clear();
    }
}

void LLVertexBuffer::coalesceAndFlushRegions(GLenum target, std::vector<MappedRegion>& regions, U8* mapped_data)
{
    if (regions.empty() || !mapped_data)
    {
        regions.clear();
        return;
    }

    std::sort(regions.begin(), regions.end(), CompareMappedRegion());

    bool has_span = false;
    U32 start = 0;
    U32 end = 0;
    for (const MappedRegion& region : regions)
    {
        if (region.mEnd < region.mStart)
        {
            continue;
        }
        if (!has_span)
        {
            start = region.mStart;
            end = region.mEnd;
            has_span = true;
        }
        else if (region.mStart <= end || (end < 0xFFFFFFFFu && region.mStart == end + 1u))
        {
            end = llmax(end, region.mEnd);
        }
        else
        {
            flush_vbo(target, start, end, mapped_data + start, mapped_data);
            start = region.mStart;
            end = region.mEnd;
        }
    }

    if (has_span)
    {
        flush_vbo(target, start, end, mapped_data + start, mapped_data);
    }
    regions.clear();
}

void LLVertexBuffer::_unmapBuffer()
{
    STOP_GLERROR;
    if (!mMapped)
    {
        return;
    }

#if LL_DARWIN || LL_ARM64
    if (gGLManager.mIsApple)
    {
        unmapBufferApple();
        return;
    }
#endif // LL_DARWIN || LL_ARM64

    if (mMegaArenaKind != MEGA_NONE)
    {
        unmapMegaArenaBuffers();
        return;
    }

    if (!mMappedVertexRegions.empty())
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_VERTEX("unmapBuffer - vertex");

        if (!glNamedBufferSubData && sGLRenderBuffer != mGLBuffer)
        {
            glBindBuffer(GL_ARRAY_BUFFER, mGLBuffer);
            sGLRenderBuffer = mGLBuffer;
        }

        coalesceAndFlushRegions(GL_ARRAY_BUFFER, mMappedVertexRegions, mMappedData);
    }

    if (!mMappedIndexRegions.empty())
    {
        LL_PROFILE_ZONE_NAMED_CATEGORY_VERTEX("unmapBuffer - index");

        if (!glNamedBufferSubData)
        {
            bindDefaultVAO();
            if (mGLIndices != sGLRenderIndices)
            {
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mGLIndices);
                sGLRenderIndices = mGLIndices;
            }
        }

        coalesceAndFlushRegions(GL_ELEMENT_ARRAY_BUFFER, mMappedIndexRegions, mMappedIndexData);
    }
}

//----------------------------------------------------------------------------

template <class T,LLVertexBuffer::AttributeType type> struct VertexBufferStrider
{
    typedef LLStrider<T> strider_t;
    static bool get(LLVertexBuffer& vbo,
                    strider_t& strider,
                    S32 index, S32 count)
    {
        if (type == LLVertexBuffer::TYPE_INDEX)
        {
            U8* ptr = vbo.mapIndexBuffer(index, count);

            if (ptr == nullptr)
            {
                LL_WARNS() << "mapIndexBuffer failed!" << LL_ENDL;
                return false;
            }

            strider = (T*)ptr;
            strider.setStride(0);
            return true;
        }
        else if (vbo.hasDataType(type))
        {
            U32 stride = LLVertexBuffer::sTypeSize[type];

            U8* ptr = vbo.mapVertexBuffer(type, index, count);

            if (ptr == nullptr)
            {
                LL_WARNS() << "mapVertexBuffer failed!" << LL_ENDL;
                return false;
            }

            strider = (T*)ptr;
            strider.setStride(stride);
            return true;
        }
        else
        {
            LL_ERRS() << "VertexBufferStrider could not find valid vertex data." << LL_ENDL;
        }
        return false;
    }
};

bool LLVertexBuffer::getVertexStrider(LLStrider<LLVector3>& strider, U32 index, S32 count)
{
    return VertexBufferStrider<LLVector3,TYPE_VERTEX>::get(*this, strider, index, count);
}
bool LLVertexBuffer::getVertexStrider(LLStrider<LLVector4a>& strider, U32 index, S32 count)
{
    return VertexBufferStrider<LLVector4a,TYPE_VERTEX>::get(*this, strider, index, count);
}
bool LLVertexBuffer::getIndexStrider(LLStrider<U16>& strider, U32 index, S32 count)
{
    llassert(mIndicesStride == 2); // cannot access 32-bit indices with U16 strider
    llassert(mIndicesType == GL_UNSIGNED_SHORT);
    return VertexBufferStrider<U16,TYPE_INDEX>::get(*this, strider, index, count);
}
bool LLVertexBuffer::getTexCoord0Strider(LLStrider<LLVector2>& strider, U32 index, S32 count)
{
    return VertexBufferStrider<LLVector2,TYPE_TEXCOORD0>::get(*this, strider, index, count);
}
bool LLVertexBuffer::getTexCoord1Strider(LLStrider<LLVector2>& strider, U32 index, S32 count)
{
    return VertexBufferStrider<LLVector2,TYPE_TEXCOORD1>::get(*this, strider, index, count);
}
bool LLVertexBuffer::getTexCoord2Strider(LLStrider<LLVector2>& strider, U32 index, S32 count)
{
    return VertexBufferStrider<LLVector2,TYPE_TEXCOORD2>::get(*this, strider, index, count);
}
bool LLVertexBuffer::getNormalStrider(LLStrider<LLVector3>& strider, U32 index, S32 count)
{
    return VertexBufferStrider<LLVector3,TYPE_NORMAL>::get(*this, strider, index, count);
}
bool LLVertexBuffer::getNormalStrider(LLStrider<LLVector4a>& strider, U32 index, S32 count)
{
    return VertexBufferStrider<LLVector4a, TYPE_NORMAL>::get(*this, strider, index, count);
}
bool LLVertexBuffer::getTangentStrider(LLStrider<LLVector3>& strider, U32 index, S32 count)
{
    return VertexBufferStrider<LLVector3,TYPE_TANGENT>::get(*this, strider, index, count);
}
bool LLVertexBuffer::getTangentStrider(LLStrider<LLVector4a>& strider, U32 index, S32 count)
{
    return VertexBufferStrider<LLVector4a,TYPE_TANGENT>::get(*this, strider, index, count);
}
bool LLVertexBuffer::getColorStrider(LLStrider<LLColor4U>& strider, U32 index, S32 count)
{
    return VertexBufferStrider<LLColor4U,TYPE_COLOR>::get(*this, strider, index, count);
}
bool LLVertexBuffer::getEmissiveStrider(LLStrider<LLColor4U>& strider, U32 index, S32 count)
{
    return VertexBufferStrider<LLColor4U,TYPE_EMISSIVE>::get(*this, strider, index, count);
}
bool LLVertexBuffer::getWeightStrider(LLStrider<F32>& strider, U32 index, S32 count)
{
    return VertexBufferStrider<F32,TYPE_WEIGHT>::get(*this, strider, index, count);
}

// <FS:Ansariel> Vectorized Weight4Strider and ClothWeightStrider by Drake Arconis
bool LLVertexBuffer::getWeight4Strider(LLStrider<LLVector4a>& strider, U32 index, S32 count)
{
    return VertexBufferStrider<LLVector4a,TYPE_WEIGHT4>::get(*this, strider, index, count);
}

bool LLVertexBuffer::getClothWeightStrider(LLStrider<LLVector4a>& strider, U32 index, S32 count)
{
    return VertexBufferStrider<LLVector4a,TYPE_CLOTHWEIGHT>::get(*this, strider, index, count);
}
// </FS:Ansariel>

//----------------------------------------------------------------------------

namespace
{
    inline bool canSkipArrayBufferBind()
    {
        static const bool sSkip = (glVertexAttribFormat && glVertexAttribIFormat && glVertexAttribBinding && glBindVertexBuffer && glNamedBufferSubData);
        return sSkip;
    }

    inline bool isAttributeMaskCompatible(U32 data_mask)
    {
        return (sConfiguredAttributeMask == data_mask)
            || (((sConfiguredAttributeMask & data_mask) == data_mask)
                && !((sConfiguredAttributeMask | data_mask) & LLVertexBuffer::MAP_EMISSIVE));
    }

    inline GLintptr resolveAttribOffset(const U32* offsets, U32 loc, U32 data_mask)
    {
        if (loc == LLVertexBuffer::TYPE_COLOR && (data_mask & LLVertexBuffer::MAP_EMISSIVE))
        {
            return static_cast<GLintptr>(offsets[LLVertexBuffer::TYPE_EMISSIVE]);
        }
        if (loc == LLVertexBuffer::TYPE_TEXTURE_INDEX)
        {
            return static_cast<GLintptr>(offsets[LLVertexBuffer::TYPE_VERTEX] + 12u);
        }
        return static_cast<GLintptr>(offsets[loc]);
    }

    void bindAttribBuffersAZDO(GLuint gl_buffer, const U32* offsets, U32 data_mask)
    {
        ensureAttribFormatReady();
        sBoundMegaArenaKind = LLVertexBuffer::MEGA_NONE;
        sMegaArenaBoundMask = 0u;
        sMegaArenaEmissiveBound = false;

        U32 mask = data_mask & ((1u << LLVertexBuffer::TYPE_MAX) - 1u);
        if ((data_mask & LLVertexBuffer::MAP_EMISSIVE) && !(data_mask & LLVertexBuffer::MAP_COLOR))
        {
            mask |= LLVertexBuffer::MAP_COLOR;
        }

        static const bool sUseMultiBind = (glBindVertexBuffers != nullptr);
        if (sUseMultiBind && mask)
        {
            const U32 first_loc = bitScanForward(mask);
            const U32 last_loc = bitScanReverse(mask);
            const U32 bit_count = popCount32(mask);
            const GLsizei count = static_cast<GLsizei>(last_loc - first_loc + 1u);
            // Only use ranged glBindVertexBuffers when the active attribute span is dense.
            // Sparse rigged shaders (e.g. shadow pass: VERTEX=0, WEIGHT4=11, JOINT=13 -> 3 bits across span 14)
            // are much cheaper via 3 direct glBindVertexBuffer calls than validating 11 unused slots in the driver.
            if (bit_count > 1u && static_cast<U32>(count) <= bit_count + 2u)
            {
                GLuint buffers[LLVertexBuffer::TYPE_MAX];
                GLintptr bind_offsets[LLVertexBuffer::TYPE_MAX];
                for (U32 loc = first_loc; loc <= last_loc; ++loc)
                {
                    const U32 slot = loc - first_loc;
                    buffers[slot] = gl_buffer;
                    bind_offsets[slot] = resolveAttribOffset(offsets, loc, data_mask);
                }
                glBindVertexBuffers(first_loc, count, buffers, bind_offsets, sAttribBindingStrides + first_loc);
                return;
            }
        }

        while (mask)
        {
            const U32 loc = bitScanForward(mask);
            mask &= (mask - 1u);
            const GLintptr off = resolveAttribOffset(offsets, loc, data_mask);
            glBindVertexBuffer(loc, gl_buffer, off, sAttribBindingStrides[loc]);
        }
    }

    struct LegacyAttribDesc
    {
        LLVertexBuffer::AttributeType loc;
        U32 mapBit;
        GLint size;
        GLenum type;
        GLboolean normalized;
        bool isInt;
        LLVertexBuffer::AttributeType strideLoc;
    };

    constexpr LegacyAttribDesc kLegacyAttribDescs[] = {
        { LLVertexBuffer::TYPE_NORMAL,        LLVertexBuffer::MAP_NORMAL,        3, GL_FLOAT,          GL_FALSE, false, LLVertexBuffer::TYPE_NORMAL },
        { LLVertexBuffer::TYPE_TEXCOORD3,     LLVertexBuffer::MAP_TEXCOORD3,     2, GL_FLOAT,          GL_FALSE, false, LLVertexBuffer::TYPE_TEXCOORD3 },
        { LLVertexBuffer::TYPE_TEXCOORD2,     LLVertexBuffer::MAP_TEXCOORD2,     2, GL_FLOAT,          GL_FALSE, false, LLVertexBuffer::TYPE_TEXCOORD2 },
        { LLVertexBuffer::TYPE_TEXCOORD1,     LLVertexBuffer::MAP_TEXCOORD1,     2, GL_FLOAT,          GL_FALSE, false, LLVertexBuffer::TYPE_TEXCOORD1 },
        { LLVertexBuffer::TYPE_TANGENT,       LLVertexBuffer::MAP_TANGENT,       4, GL_FLOAT,          GL_FALSE, false, LLVertexBuffer::TYPE_TANGENT },
        { LLVertexBuffer::TYPE_TEXCOORD0,     LLVertexBuffer::MAP_TEXCOORD0,     2, GL_FLOAT,          GL_FALSE, false, LLVertexBuffer::TYPE_TEXCOORD0 },
        { LLVertexBuffer::TYPE_COLOR,         LLVertexBuffer::MAP_COLOR,         4, GL_UNSIGNED_BYTE,  GL_TRUE,  false, LLVertexBuffer::TYPE_COLOR },
        { LLVertexBuffer::TYPE_EMISSIVE,      LLVertexBuffer::MAP_EMISSIVE,      4, GL_UNSIGNED_BYTE,  GL_TRUE,  false, LLVertexBuffer::TYPE_EMISSIVE },
        { LLVertexBuffer::TYPE_WEIGHT,        LLVertexBuffer::MAP_WEIGHT,        1, GL_FLOAT,          GL_FALSE, false, LLVertexBuffer::TYPE_WEIGHT },
        { LLVertexBuffer::TYPE_WEIGHT4,       LLVertexBuffer::MAP_WEIGHT4,       4, GL_FLOAT,          GL_FALSE, false, LLVertexBuffer::TYPE_WEIGHT4 },
        { LLVertexBuffer::TYPE_JOINT,         LLVertexBuffer::MAP_JOINT,         4, GL_UNSIGNED_SHORT, GL_FALSE, true,  LLVertexBuffer::TYPE_JOINT },
        { LLVertexBuffer::TYPE_CLOTHWEIGHT,   LLVertexBuffer::MAP_CLOTHWEIGHT,   4, GL_FLOAT,          GL_TRUE,  false, LLVertexBuffer::TYPE_CLOTHWEIGHT },
        { LLVertexBuffer::TYPE_TEXTURE_INDEX, LLVertexBuffer::MAP_TEXTURE_INDEX, 1, GL_UNSIGNED_INT,   GL_FALSE, true,  LLVertexBuffer::TYPE_VERTEX },
        { LLVertexBuffer::TYPE_VERTEX,        LLVertexBuffer::MAP_VERTEX,        3, GL_FLOAT,          GL_FALSE, false, LLVertexBuffer::TYPE_VERTEX },
    };

    void setupVertexAttribPointersLegacy(const U32* offsets, U32 data_mask)
    {
        U32 effective_mask = data_mask;
        if ((data_mask & LLVertexBuffer::MAP_EMISSIVE) && !(data_mask & LLVertexBuffer::MAP_COLOR))
        {
            // Map emissive to color channel when color is not also being bound to avoid unnecessary shader swaps
            effective_mask |= LLVertexBuffer::MAP_COLOR;
        }
        for (const LegacyAttribDesc& desc : kLegacyAttribDescs)
        {
            if (!(effective_mask & desc.mapBit))
            {
                continue;
            }
            const void* ptr = reinterpret_cast<const void*>(resolveAttribOffset(offsets, desc.loc, data_mask));
            const GLsizei stride = static_cast<GLsizei>(LLVertexBuffer::sTypeSize[desc.strideLoc]);
            if (desc.isInt)
            {
                glVertexAttribIPointer(desc.loc, desc.size, desc.type, stride, ptr);
            }
            else
            {
                glVertexAttribPointer(desc.loc, desc.size, desc.type, desc.normalized, stride, ptr);
            }
        }
    }
}

void LLVertexBuffer::ensureUnmappedBeforeDraw(bool warn_unmapped)
{
    if (!mMapped)
    {
        return;
    }
    if (warn_unmapped)
    {
        LL_WARNS_ONCE() << "Missing call to unmapBuffer or flushBuffers" << LL_ENDL;
    }
    _unmapBuffer();
    mMapped = false;
    eraseFromMappedBuffers(this);
}

bool LLVertexBuffer::isAttributeStateCurrent(U32 data_mask) const
{
    return !mMapped
        && (canSkipArrayBufferBind() || sGLRenderBuffer == mGLBuffer)
        && sGLRenderIndices == mGLIndices
        && sConfiguredAttributeBuffer == mGLBuffer
        && sConfiguredAttributeLayoutID == mAttributeLayoutID
        && isAttributeMaskCompatible(data_mask);
}

// Set for rendering
void LLVertexBuffer::setBuffer()
{
    STOP_GLERROR;

    LLRenderTarget::ensureBackbufferBound();

    const U32 data_mask = LLGLSLShader::sCurBoundShaderPtr->mAttributeMask;

    if (mMegaArenaKind != MEGA_NONE)
    {
        ensureUnmappedBeforeDraw(false);
        bindMegaArenaForDraw(data_mask, mMegaArenaKind);
        STOP_GLERROR;
        return;
    }

    bindDefaultVAO();

    if (isAttributeStateCurrent(data_mask))
    {
        return;
    }

    ensureUnmappedBeforeDraw(true);

    // no data may be pending
    llassert(mMappedVertexRegions.empty());
    llassert(mMappedIndexRegions.empty());

    // a shader must be bound
    llassert(LLGLSLShader::sCurBoundShaderPtr);

    // this Vertex Buffer must provide all necessary attributes for currently bound shader
    llassert_msg((data_mask & mTypeMask) == data_mask,
        "Attribute mask mismatch! mTypeMask should be a superset of data_mask.  data_mask: 0x"
                << std::hex << data_mask << " mTypeMask: 0x" << mTypeMask << " Missing: 0x" << (data_mask & ~mTypeMask) << std::dec);

    // <FS:Beq> Do not mistake allocation/upload bindings for configured draw pointers.
    if (!canSkipArrayBufferBind() && sGLRenderBuffer != mGLBuffer)
    {
        glBindBuffer(GL_ARRAY_BUFFER, mGLBuffer);
        sGLRenderBuffer = mGLBuffer;
    }

    // Upload binding, attribute enables and attribute pointers are independent
    // state. Only setupVertexBuffer() can mark this layout/mask as configured.
    if (sConfiguredAttributeLayoutID != mAttributeLayoutID
        || sConfiguredAttributeBuffer != mGLBuffer
        || !isAttributeMaskCompatible(data_mask))
    {
        setupVertexBuffer();
    }
    // </FS:Beq>

    if (mGLIndices != sGLRenderIndices)
    {
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, mGLIndices);
        sGLRenderIndices = mGLIndices;
    }

    STOP_GLERROR;
}


// virtual (default)
void LLVertexBuffer::setupVertexBuffer()
{
    STOP_GLERROR;

    const U32 data_mask = LLGLSLShader::sCurBoundShaderPtr->mAttributeMask;

    static const bool sUseAttribBinding = (glVertexAttribFormat && glVertexAttribIFormat && glVertexAttribBinding && glBindVertexBuffer);

    if ((sUseAttribBinding || sGLRenderBuffer == mGLBuffer)
        && sGLRenderIndices == mGLIndices
        && sConfiguredAttributeBuffer == mGLBuffer
        && sConfiguredAttributeLayoutID == mAttributeLayoutID
        && sConfiguredAttributeMask == data_mask)
    {
        return;
    }

    if (sUseAttribBinding)
    {
        bindAttribBuffersAZDO(mGLBuffer, mOffsets, data_mask);
    }
    else
    {
        setupVertexAttribPointersLegacy(mOffsets, data_mask);
    }

    // <FS:Beq> Record only the layout whose pointers were actually submitted.
    sConfiguredAttributeLayoutID = mAttributeLayoutID;
    sConfiguredAttributeBuffer = mGLBuffer;
    sConfiguredAttributeMask = data_mask;
    // </FS:Beq>
    STOP_GLERROR;
}

void LLVertexBuffer::setPositionData(const LLVector4a* data)
{
    setPositionData(data, 0, getNumVerts());
}

void LLVertexBuffer::setTexCoord0Data(const LLVector2* data)
{
    setTexCoord0Data(data, 0, getNumVerts());
}

void LLVertexBuffer::setTexCoord1Data(const LLVector2* data)
{
    setTexCoord1Data(data, 0, getNumVerts());
}

void LLVertexBuffer::setColorData(const LLColor4U* data)
{
    setColorData(data, 0, getNumVerts());
}

void LLVertexBuffer::setNormalData(const LLVector4a* data)
{
    setNormalData(data, 0, getNumVerts());
}

void LLVertexBuffer::setTangentData(const LLVector4a* data)
{
    setTangentData(data, 0, getNumVerts());
}

void LLVertexBuffer::setWeight4Data(const LLVector4a* data)
{
    setWeight4Data(data, 0, getNumVerts());
}

void LLVertexBuffer::setJointData(const U64* data)
{
    setJointData(data, 0, getNumVerts());
}

void LLVertexBuffer::setIndexData(const U16* data)
{
    setIndexData(data, 0, getNumIndices());
}

void LLVertexBuffer::setIndexData(const U32* data)
{
    if (mMegaArenaKind != MEGA_NONE)
    {
        llassert_msg(false, "32-bit indices are unsupported on MegaArena vertex buffers");
        LL_WARNS_ONCE() << "Ignoring 32-bit setIndexData() on MegaArena vertex buffer" << LL_ENDL;
        return;
    }
    if (mIndicesType != GL_UNSIGNED_INT)
    { // HACK -- vertex buffers are initialized as 16-bit indices, but can be switched to 32-bit indices
        mIndicesType = GL_UNSIGNED_INT;
        mIndicesStride = 4;
        mNumIndices /= 2;
    }
    setIndexData(data, 0, getNumIndices());
}

void LLVertexBuffer::setPositionData(const LLVector4a* data, U32 offset, U32 count)
{
    if (!data || count == 0)
    {
        return;
    }
    const U32 start = offset * sizeof(LLVector4a);
    const U32 end = start + count * sizeof(LLVector4a) - 1u;
    flush_vbo(GL_ARRAY_BUFFER, start, end, data, mMappedData);
}

void LLVertexBuffer::setNormalData(const LLVector4a* data, U32 offset, U32 count)
{
    if (!data || count == 0)
    {
        return;
    }
    const U32 stride = sTypeSize[TYPE_NORMAL];
    const U32 start = mOffsets[TYPE_NORMAL] + offset * stride;
    const U32 end = start + count * stride - 1u;
    flush_vbo(GL_ARRAY_BUFFER, start, end, data, mMappedData);
}

void LLVertexBuffer::setTexCoord0Data(const LLVector2* data, U32 offset, U32 count)
{
    if (!data || count == 0)
    {
        return;
    }
    const U32 stride = sTypeSize[TYPE_TEXCOORD0];
    const U32 start = mOffsets[TYPE_TEXCOORD0] + offset * stride;
    const U32 end = start + count * stride - 1u;
    flush_vbo(GL_ARRAY_BUFFER, start, end, data, mMappedData);
}

void LLVertexBuffer::setTexCoord1Data(const LLVector2* data, U32 offset, U32 count)
{
    if (!data || count == 0)
    {
        return;
    }
    const U32 stride = sTypeSize[TYPE_TEXCOORD1];
    const U32 start = mOffsets[TYPE_TEXCOORD1] + offset * stride;
    const U32 end = start + count * stride - 1u;
    flush_vbo(GL_ARRAY_BUFFER, start, end, data, mMappedData);
}

void LLVertexBuffer::setColorData(const LLColor4U* data, U32 offset, U32 count)
{
    if (!data || count == 0)
    {
        return;
    }
    const U32 stride = sTypeSize[TYPE_COLOR];
    const U32 start = mOffsets[TYPE_COLOR] + offset * stride;
    const U32 end = start + count * stride - 1u;
    flush_vbo(GL_ARRAY_BUFFER, start, end, data, mMappedData);
}

void LLVertexBuffer::setTangentData(const LLVector4a* data, U32 offset, U32 count)
{
    if (!data || count == 0)
    {
        return;
    }
    const U32 stride = sTypeSize[TYPE_TANGENT];
    const U32 start = mOffsets[TYPE_TANGENT] + offset * stride;
    const U32 end = start + count * stride - 1u;
    flush_vbo(GL_ARRAY_BUFFER, start, end, data, mMappedData);
}

void LLVertexBuffer::setWeight4Data(const LLVector4a* data, U32 offset, U32 count)
{
    if (!data || count == 0)
    {
        return;
    }
    const U32 stride = sTypeSize[TYPE_WEIGHT4];
    const U32 start = mOffsets[TYPE_WEIGHT4] + offset * stride;
    const U32 end = start + count * stride - 1u;
    flush_vbo(GL_ARRAY_BUFFER, start, end, data, mMappedData);
}

void LLVertexBuffer::setJointData(const U64* data, U32 offset, U32 count)
{
    if (!data || count == 0)
    {
        return;
    }
    const U32 stride = sTypeSize[TYPE_JOINT];
    const U32 start = mOffsets[TYPE_JOINT] + offset * stride;
    const U32 end = start + count * stride - 1u;
    flush_vbo(GL_ARRAY_BUFFER, start, end, data, mMappedData);
}

void LLVertexBuffer::setIndexData(const U16* data, U32 offset, U32 count)
{
    if (!data || count == 0)
    {
        return;
    }
    const U32 start = offset * sizeof(U16);
    const U32 end = start + count * sizeof(U16) - 1u;
    flush_vbo(GL_ELEMENT_ARRAY_BUFFER, start, end, data, mMappedIndexData);
}

void LLVertexBuffer::setIndexData(const U32* data, U32 offset, U32 count)
{
    if (mMegaArenaKind != MEGA_NONE)
    {
        llassert_msg(false, "32-bit indices are unsupported on MegaArena vertex buffers");
        LL_WARNS_ONCE() << "Ignoring 32-bit setIndexData() on MegaArena vertex buffer" << LL_ENDL;
        return;
    }
    if (mIndicesType != GL_UNSIGNED_INT)
    { // HACK -- vertex buffers are initialized as 16-bit indices, but can be switched to 32-bit indices
        mIndicesType = GL_UNSIGNED_INT;
        mIndicesStride = 4;
        mNumIndices /= 2;
    }
    if (!data || count == 0)
    {
        return;
    }
    const U32 start = offset * sizeof(U32);
    const U32 end = start + count * sizeof(U32) - 1u;
    flush_vbo(GL_ELEMENT_ARRAY_BUFFER, start, end, data, mMappedIndexData);
}




