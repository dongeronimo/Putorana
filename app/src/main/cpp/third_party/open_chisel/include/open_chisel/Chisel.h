// The MIT License (MIT)
// Copyright (c) 2014 Matthew Klingensmith and Ivan Dryanovski
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

#ifndef CHISEL_H_
#define CHISEL_H_

#include <open_chisel/threading/Threading.h>
#include <open_chisel/ChunkManager.h>
#include <open_chisel/ProjectionIntegrator.h>
#include <open_chisel/geometry/Geometry.h>
#include <open_chisel/camera/PinholeCamera.h>
#include <open_chisel/camera/DepthImage.h>
#include <open_chisel/geometry/Frustum.h>
#include <open_chisel/pointcloud/PointCloud.h>

namespace chisel
{

    class Chisel
    {
        public:
            Chisel();
            Chisel(const Eigen::Vector3i& chunkSize, float voxelResolution, bool useColor);
            ~Chisel();

            inline const ChunkManager& GetChunkManager() const { return chunkManager; }
            inline ChunkManager& GetMutableChunkManager() { return chunkManager; }

            // LOCAL MODIFICATION: what the last IntegrateDepthScan actually did,
            // for the probe in putorana::recon. Integration walks every voxel of
            // every chunk the frustum touches, so these are the numbers the cost
            // is a function of; the map's total chunk count is not.
            inline size_t GetLastChunksTouched() const { return lastChunksTouched; }
            inline size_t GetLastChunksDiscarded() const { return lastChunksDiscarded; }
            inline float GetLastFrustumNear() const { return lastFrustumNear; }
            inline float GetLastFrustumFar() const { return lastFrustumFar; }
            inline void SetChunkManager(const ChunkManager& manager) { chunkManager = manager; }

            void IntegratePointCloud(const ProjectionIntegrator& integrator,
                                     const PointCloud& cloud,
                                     const Transform& extrinsic,
                                     float maxDist);

            template <class DataType> void IntegrateDepthScan(const ProjectionIntegrator& integrator,
                                                              const std::shared_ptr<const DepthImage<DataType> >& depthImage,
                                                              const Transform& extrinsic,
                                                              const PinholeCamera& camera)
            {
                    DataType minimum, maximum, mean;
                    depthImage->GetStats(minimum, maximum, mean);

                    Frustum frustum;
                    PinholeCamera cameraCopy = camera;
                    cameraCopy.SetNearPlane(static_cast<float>(minimum));
                    cameraCopy.SetFarPlane(static_cast<float>(maximum));

                    cameraCopy.SetupFrustum(extrinsic, &frustum);

                    ChunkIDList chunksIntersecting;
                    chunkManager.GetChunkIDsIntersecting(frustum, &chunksIntersecting);

                    // LOCAL MODIFICATION: the numbers that actually drive this
                    // call's cost, recorded for the probe in Reconstruction.
                    //
                    // Integration is per VOXEL of every chunk the frustum
                    // touches, so `chunks touched` is the quantity to watch, and
                    // it is not the same as the chunk count the map holds: the
                    // frustum reaches chunks that hold nothing, and allocates
                    // them. The near and far planes come from the depth image's
                    // own min and max, which is why the frustum (and so this
                    // count) grows with whatever the sensor happened to see
                    // furthest this frame.
                    lastChunksTouched = chunksIntersecting.size();
                    lastFrustumNear = static_cast<float>(minimum);
                    lastFrustumFar = static_cast<float>(maximum);

                    std::mutex mutex;
                    ChunkIDList garbageChunks;
                    for(const ChunkID& chunkID : chunksIntersecting)
                    //parallel_for(chunksIntersecting.begin(), chunksIntersecting.end(), [&](const ChunkID& chunkID)
                    {
                        bool chunkNew = false;

                        mutex.lock();
                        if (!chunkManager.HasChunk(chunkID))
                        {
                           chunkNew = true;
                           chunkManager.CreateChunk(chunkID);
                        }

                        ChunkPtr chunk = chunkManager.GetChunk(chunkID);
                        mutex.unlock();

                        bool needsUpdate = integrator.Integrate(depthImage, camera, extrinsic, chunk.get());

                        mutex.lock();
                        if (needsUpdate)
                        {
                            for (int dx = -1; dx <= 1; dx++)
                            {
                                for (int dy = -1; dy <= 1; dy++)
                                {
                                    for (int dz = -1; dz <= 1; dz++)
                                    {
                                        meshesToUpdate[chunkID + ChunkID(dx, dy, dz)] = true;
                                    }
                                }
                            }
                        }
                        else if(chunkNew)
                        {
                            garbageChunks.push_back(chunkID);
                        }
                        mutex.unlock();
                    }
                    //);
                    // LOCAL MODIFICATION: chunks the frustum reached that held
                    // nothing and are being handed straight back. A large share
                    // here is wasted work: every one of them was allocated and
                    // had all of its voxels projected before being discarded.
                    lastChunksDiscarded = garbageChunks.size();
                    GarbageCollect(garbageChunks);
                    //chunkManager.PrintMemoryStatistics();
            }

            template <class DataType, class ColorType> void IntegrateDepthScanColor(const ProjectionIntegrator& integrator, const std::shared_ptr<const DepthImage<DataType> >& depthImage,  const Transform& depthExtrinsic, const PinholeCamera& depthCamera, const std::shared_ptr<const ColorImage<ColorType> >& colorImage, const Transform& colorExtrinsic, const PinholeCamera& colorCamera)
            {
                    Frustum frustum;
                    depthCamera.SetupFrustum(depthExtrinsic, &frustum);

                    ChunkIDList chunksIntersecting;
                    chunkManager.GetChunkIDsIntersecting(frustum, &chunksIntersecting);

                    std::mutex mutex;
                    ChunkIDList garbageChunks;
                    //for ( const ChunkID& chunkID : chunksIntersecting)
                    parallel_for(chunksIntersecting.begin(), chunksIntersecting.end(), [&](const ChunkID& chunkID)
                    {

                        mutex.lock();
                        bool chunkNew = false;
                        if (!chunkManager.HasChunk(chunkID))
                        {
                           chunkNew = true;
                           chunkManager.CreateChunk(chunkID);
                        }

                        ChunkPtr chunk = chunkManager.GetChunk(chunkID);
                        mutex.unlock();


                        bool needsUpdate = integrator.IntegrateColor(depthImage, depthCamera, depthExtrinsic, colorImage, colorCamera, colorExtrinsic, chunk.get());

                        mutex.lock();
                        if (needsUpdate)
                        {
                            for (int dx = -1; dx <= 1; dx++)
                            {
                                for (int dy = -1; dy <= 1; dy++)
                                {
                                    for (int dz = -1; dz <= 1; dz++)
                                    {
                                        meshesToUpdate[chunkID + ChunkID(dx, dy, dz)] = true;
                                    }
                                }
                            }
                        }
                        else if(chunkNew)
                        {
                            garbageChunks.push_back(chunkID);
                        }
                        mutex.unlock();
                    }
                    );

                    GarbageCollect(garbageChunks);
                    //chunkManager.PrintMemoryStatistics();
            }

            void GarbageCollect(const ChunkIDList& chunks);
            void UpdateMeshes();

            bool SaveAllMeshesToPLY(const std::string& filename);
            void Reset();

            const ChunkSet& GetMeshesToUpdate() const { return meshesToUpdate; }

            // LOCAL MODIFICATION: mutable access to the dirty set.
            //
            // Upstream's only way to remesh is UpdateMeshes(), which does EVERY
            // dirty chunk and then clears the set. Sweeping a room dirties
            // hundreds at once -- integration marks the whole 3x3x3 neighbourhood
            // of every touched chunk, a few lines above -- and marching cubes on
            // all of them inside one frame is a dropped frame.
            //
            // With this, a caller can take a bounded number per frame and leave
            // the rest marked, which is what putorana::recon::Reconstruction does.
            ChunkSet& GetMutableMeshesToUpdate() { return meshesToUpdate; }

        protected:
            ChunkManager chunkManager;
            ChunkSet meshesToUpdate;

            // LOCAL MODIFICATION: see the getters above.
            size_t lastChunksTouched = 0;
            size_t lastChunksDiscarded = 0;
            float lastFrustumNear = 0.0f;
            float lastFrustumFar = 0.0f;

    };
    typedef std::shared_ptr<Chisel> ChiselPtr;
    typedef std::shared_ptr<const Chisel> ChiselConstPtr;

} // namespace chisel 

#endif // CHISEL_H_ 
