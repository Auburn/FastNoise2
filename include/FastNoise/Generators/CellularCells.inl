#pragma once
#include <array>
#include <utility>

#include "Distance.inl"

// Cellular noise has one feature point in every cell of a unit grid. A cellular node searches the cells around a position for the closest
// points and outputs something about them. This file has the cells and what a search keeps, CellularPruned.inl and CellularFloor.inl have
// the ways to search
//
// Types that hold registers have the register types as template arguments: their names have to differ between feature sets

// Unrolls a loop over the cells of a search. Arrays are then only indexed by constants and can stay in registers, without it clang's 2D
// searches measured 6% slower on AVX2 and 20% on AVX512. Not for MSVC, its optimiser needs several times as long for the unrolled cells
#if defined( __clang__ ) || defined( __GNUC__ )
#define FASTNOISE_UNROLL_CELLS _Pragma( "GCC unroll 9" )
#else
#define FASTNOISE_UNROLL_CELLS
#endif

namespace FastNoise
{
    // Hash of a cell, key = seed ^ the primed coordinates of the cell's centre, see PrimeCoord(). The high half is folded into the low half,
    // that repeats every few cells on its own
    // What the bits of a hash are used for is only known to CellPointDirection(), CellSizeJitter() and CellValue()
    template<typename I>
    FS_FORCEINLINE static I CellHash( I key )
    {
        I hash = HashPrimesHB( key );
        return hash ^ FS::BitShiftRightZeroExtend( hash, 16 );
    }

    // Direction from a cell's centre to its feature point, returns 1 / its length
    // Each axis has a field of hash bits, shifted to the top of a signed integer so that it is centred on 0. The bits below only add a
    // little noise. On x the first one is always set, half a step of the field: the length is never 0
    template<int D, typename I, typename F>
    FS_FORCEINLINE static F CellPointDirection( I hash, F* direction )
    {
        if constexpr( D == 2 )
        {
            direction[0] = FS::Convert<float>( ( hash << 21 ) | I( 1 << 20 ) );
            direction[1] = FS::Convert<float>( hash );
        }
        else if constexpr( D == 3 )
        {
            direction[0] = FS::Convert<float>( ( hash << 22 ) | I( 1 << 21 ) );
            direction[1] = FS::Convert<float>( hash << 11 );
            direction[2] = FS::Convert<float>( hash );
        }
        else
        {
            // z and w are the high half. x and y can't be the low half, x ^ z and y ^ w would still repeat every few cells
            I square = hash * hash;
            direction[0] = FS::Convert<float>( square | I( 1 << 23 ) );
            direction[1] = FS::Convert<float>( square << 8 );
            direction[2] = FS::Convert<float>( hash << 8 );
            direction[3] = FS::Convert<float>( hash );
        }

        F lengthSqr = direction[0] * direction[0];
        for( int d = 1; d < D; d++ )
        {
            lengthSqr = Fused::FMulAdd( direction[d], direction[d], lengthSqr );
        }
        return FS::InvSqrt( lengthSqr );
    }

    // A cell's random value for size jitter, in [0, kCellSizeJitterMax]
    template<int D>
    static constexpr int kCellSizeJitterMax = D == 2 ? 0x3ff : ( D == 3 ? 0xffff : 0xfffff );

    template<int D>
    FS_FORCEINLINE static float32v CellSizeJitter( int32v hash )
    {
        return FS::Convert<float>( ( D == 2 ? hash >> 11 : hash ) & int32v( kCellSizeJitterMax<D> ) );
    }

    // The value of a cell that CellularValue outputs, in [-kValueBounds, kValueBounds]. Hashed again, the top bits of the hash and of its
    // square are coordinates of the feature point
    FS_FORCEINLINE static float32v CellValue( int32v hash )
    {
        return FS::Convert<float>( HashPrimesHB( hash ) );
    }

    // Distance of the feature points from their cell's centre, at grid jitter 1
    template<int D>
    static constexpr float kCellJitter = D == 2 ? 0.437016f : ( D == 3 ? 0.396144f : 0.366025f );

    // With less jitter many distances are equal. The order of the cells then decides which one wins, it has to be the same for all lanes:
    // only the search of all cells in linear order is used
    static constexpr float kMinCellJitter = 1e-4f;

    // Position and settings of a search. VARIANT is the CellVariant of the kernel
    template<typename VARIANT, int D, typename F = float32v, typename I = int32v>
    struct CellQuery
    {
        const F* pos; // Scaled. An array outside of this struct: it is indexed in loops, the members here can stay in registers
        I sourceSeed, seed;
        F jitter; // Distance of the feature points from their cell's centre
        F sizeJitter, minSizeFactor; // Distances are multiplied by 1 + sizeJitter * CellSizeJitter(), at least by minSizeFactor
        F minkowskiP;
        bool floorCellsAlwaysSuffice; // The jitter is within FloorCellsJitterLimit()

        // Settings of the node. Read through the functions below they are constants if the variant fixes them
        DistanceMetric metric;
        bool sizeJitterActive;
        int last; // Index of the furthest point the output needs, the closest is 0

        FS_FORCEINLINE DistanceMetric Metric() const { return VARIANT::kFixed ? VARIANT::kMetric : metric; }
        FS_FORCEINLINE bool HasSizeJitter() const { return VARIANT::kFixed ? VARIANT::kSizeJitter : sizeJitterActive; }
        FS_FORCEINLINE int Last() const { return VARIANT::kFixed ? VARIANT::kCount - 1 : last; }
    };

    // N infinite distances. Not std::array::fill(): MSVC calls an out of line std::fill_n for it
    template<int N, typename F = float32v>
    FS_FORCEINLINE static std::array<F, N> InfiniteDistances()
    {
        std::array<F, N> distance;
        for( F& d : distance )
        {
            d = F( kInfinity );
        }
        return distance;
    }

    // array[index], only indexed by constants so that the array can stay in registers
    template<typename T, size_t N>
    FS_FORCEINLINE static T ValueAt( const std::array<T, N>& array, int index )
    {
        T value = array[0];
        for( size_t i = 1; i < N; i++ )
        {
            if( index == (int)i )
            {
                value = array[i];
            }
        }
        return value;
    }

    // What a search keeps of the closest feature points, one type per node. Visit() adds a point
    // kAbsolute: points are positions in the grid, otherwise they are relative to the searched position

    // CellularValue: hashes and distances, sorted up to index last
    template<int COUNT, int D, typename F = float32v, typename I = int32v>
    struct NearestHashes
    {
        static constexpr bool kAbsolute = false;

        std::array<F, COUNT> distance = InfiniteDistances<COUNT>();
        std::array<I, COUNT> hash = {};

        FS_FORCEINLINE void Visit( F newDistance, I newHash, const F*, int last )
        {
            for( int i = 0; i < COUNT; i++ )
            {
                auto closer = newDistance < distance[i];

                I localHash = hash[i];
                hash[i] = FS::Select( closer, newHash, hash[i] );

                if( i >= last )
                {
                    distance[i] = FS::Select( closer, newDistance, distance[i] );
                    break;
                }

                // Same as selecting on closer (incl. ties), but SSE2 doesn't match these selects to min/max itself
                F localDistance = distance[i];
                distance[i] = FS::Min( newDistance, distance[i] );
                newDistance = FS::Max( localDistance, newDistance );
                newHash = FS::Select( closer, localHash, newHash );
            }
        }
    };

    // CellularDistance: sorted distances
    template<int COUNT, int D, typename F = float32v, typename I = int32v>
    struct NearestDistances
    {
        static constexpr bool kAbsolute = false;

        std::array<F, COUNT> distance = InfiniteDistances<COUNT>();

        FS_FORCEINLINE void Visit( F newDistance, I, const F*, int )
        {
            for( int i = COUNT - 1; i > 0; i-- )
            {
                distance[i] = FS::Max( FS::Min( distance[i], newDistance ), distance[i - 1] );
            }
            distance[0] = FS::Min( distance[0], newDistance );
        }
    };

    // CellularLookup: the closest point, absolute so that it is the same for all positions in its cell
    template<int COUNT, int D, typename F = float32v, typename I = int32v>
    struct NearestPoint
    {
        static_assert( COUNT == 1 );
        static constexpr bool kAbsolute = true;

        std::array<F, 1> distance = InfiniteDistances<1>();
        std::array<F, D> point = {};

        FS_FORCEINLINE void Visit( F newDistance, I, const F* newPoint, int )
        {
            auto closer = newDistance < distance[0];
            distance[0] = FS::Min( newDistance, distance[0] );

            for( int d = 0; d < D; d++ )
            {
                point[d] = FS::Select( closer, newPoint[d], point[d] );
            }
        }
    };

    // The cells around a position, with 3 slots per axis. A cell is an array of its slot on each axis
    template<int D, typename F = float32v, typename I = int32v>
    struct CellGrid
    {
        F centre[D][3]; // Absolute or relative, see kAbsolute
        I primed[D][3]; // Primed coordinates, with the seed on axis 0
    };

    template<int D, typename F = float32v, typename I = int32v>
    struct FeaturePoint
    {
        F pos[D]; // Absolute or relative, as the grid
        I hash; // Of its cell
    };

    // hash: of the cell, direction and invLength: from its CellPointDirection()
    template<typename V, int D>
    FS_FORCEINLINE static FeaturePoint<D> GetFeaturePoint( const CellQuery<V, D>& in, const CellGrid<D>& grid, const int8_t ( &cell )[D],
                                                           int32v hash, const float32v* direction, float32v invLength )
    {
        FeaturePoint<D> point;
        point.hash = hash;
        float32v scale = in.jitter * invLength;
        for( int d = 0; d < D; d++ )
        {
            point.pos[d] = Fused::FMulAdd( direction[d], scale, grid.centre[d][cell[d]] );
        }
        return point;
    }

    template<typename V, int D>
    FS_FORCEINLINE static FeaturePoint<D> GetFeaturePoint( const CellQuery<V, D>& in, const CellGrid<D>& grid, const int8_t ( &cell )[D] )
    {
        int32v key = grid.primed[0][cell[0]];
        for( int d = 1; d < D; d++ )
        {
            key ^= grid.primed[d][cell[d]];
        }
        int32v hash = CellHash( key );

        float32v direction[D];
        float32v invLength = CellPointDirection<D>( hash, direction );
        return GetFeaturePoint( in, grid, cell, hash, direction, invLength );
    }

    // Adds a feature point to nearest
    template<typename V, int D, typename T>
    FS_FORCEINLINE static void VisitPoint( const CellQuery<V, D>& in, const FeaturePoint<D>& point, T& nearest )
    {
        float32v delta[D];
        for( int d = 0; d < D; d++ )
        {
            delta[d] = T::kAbsolute ? point.pos[d] - in.pos[d] : point.pos[d];
        }

        float32v distance = V::Distance( in.Metric(), in.minkowskiP, delta );
        if( in.HasSizeJitter() )
        {
            // Not Fused, that measured slower
            distance *= FS::FMulAdd( in.sizeJitter, CellSizeJitter<D>( point.hash ), float32v( 1 ) );
        }
        nearest.Visit( distance, point.hash, point.pos, in.Last() );
    }

    // Slots [-1, 0, +1] from the closest cell centre, or per lane [near side, 0, far side]
    template<typename T, typename V, int D>
    FS_FORCEINLINE static void InitNeighbourCells( const CellQuery<V, D>& in, CellGrid<D>& grid, bool nearFirst )
    {
        for( int d = 0; d < D; d++ )
        {
            int32v cell = FS::Convert<int32_t>( in.pos[d] );
            float32v centre = FS::Convert<float>( cell );
            int32v primed = PrimeCoord( cell, d );
            int32v seed = d == 0 ? in.seed : int32v( 0 );

            int32v primedStep( -Primes::Lookup[d] );
            float32v step( -1 );
            if( nearFirst )
            {
                mask32v up = in.pos[d] >= centre; // The near side is a floor cell too: see FloorCells
                primedStep = FS::Select( up, int32v( Primes::Lookup[d] ), primedStep );
                step = FS::Select( up, float32v( 1 ), step );
            }
            if( !T::kAbsolute )
            {
                centre -= in.pos[d];
            }

            grid.centre[d][0] = centre + step;
            grid.centre[d][1] = centre;
            grid.centre[d][2] = centre - step;
            grid.primed[d][0] = ( primed + primedStep ) ^ seed;
            grid.primed[d][1] = primed ^ seed;
            grid.primed[d][2] = ( primed - primedStep ) ^ seed;
        }
    }

    // Adds the feature points of a constant array of cells to nearest
    template<size_t N, typename V, int D, typename T>
    FS_FORCEINLINE static void VisitCells( const CellQuery<V, D>& in, const CellGrid<D>& grid, const int8_t ( &cells )[N][D], T& nearest )
    {
        // All points first: they don't depend on each other, the visits do
        FeaturePoint<D> points[N];
        FASTNOISE_UNROLL_CELLS
        for( size_t c = 0; c < N; c++ )
        {
            points[c] = GetFeaturePoint( in, grid, cells[c] );
        }
        FASTNOISE_UNROLL_CELLS
        for( const FeaturePoint<D>& point : points )
        {
            VisitPoint( in, point, nearest );
        }
    }

    // Upper bound of the distance between a feature point and its cell's centre, with slack for approximate InvSqrt and rounding
    template<typename T, typename V, int D>
    FS_FORCEINLINE static float32v MaxPointRadius( const CellQuery<V, D>& in )
    {
        float32v radius = Fused::FMulAdd( FS::Abs( in.jitter ), float32v( 1 + 1.f / 512 ), float32v( 1.f / ( 1 << 20 ) ) );
        if constexpr( T::kAbsolute )
        {
            for( int d = 0; d < D; d++ )
            {
                radius = Fused::FMulAdd( FS::Abs( in.pos[d] ), float32v( 1.f / ( 1 << 21 ) ), radius );
            }
        }
        return radius;
    }

    FS_FORCEINLINE static bool AllLanes( mask32v m )
    {
        // ARM has no movemask, BitMask() takes several instructions there
        if constexpr( mask32v::FeatureFlags & FastSIMD::FeatureFlag::ARM ) return !FS::AnyMask( ~m );
        else return FS::BitMask( m ) == (FS::BitStorage<mask32v::ElementCount>)( ~0ull >> ( 64 - mask32v::ElementCount ) );
    }

    // All lanes are within 1 of lane 0 on every axis. One axis at a time: unrelated positions already differ on the first
    template<int D>
    FS_FORCEINLINE static bool IsCoherent( const float32v* pos )
    {
        for( int d = 0; d < D; d++ )
        {
            if( !AllLanes( FS::Abs( pos[d] - float32v( FS::Extract0( pos[d] ) ) ) <= float32v( 1 ) ) )
            {
                return false;
            }
        }
        return true;
    }
}
