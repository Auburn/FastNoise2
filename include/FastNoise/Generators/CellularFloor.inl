#pragma once
#include "CellularCells.inl"
#include "LatticeBlock.inl"

// Searches the 2^D cells around a position: the cells of its floor and floor + 1 on each axis. They usually hold the closest feature point

namespace FastNoise
{
    // If the feature points aren't further than this from their cell's centre the closest one always is in the 2^D cells. 0: no such limit
    // Euclidean: ( sqrt( 1 + ( D - 1 ) / 4 ) - sqrt( ( D - 1 ) / 4 ) ) / 2, worst case at the middle of an edge between cell centres
    // Manhattan: 1 / ( 2 * sqrt( D ) ), larger in 2D/3D so that Hybrid (their sum) can use the Euclidean limit
    static constexpr float FloorCellsJitterLimit( DistanceMetric metric, int d )
    {
        switch( metric )
        {
        case DistanceMetric::LengthSquared:
        case DistanceMetric::Manhattan:
        case DistanceMetric::Hybrid:
            return d == 2 ? 0.309017f : 0.258819f;
        case DistanceMetric::MaxAxis:
            return 0.25f;
        default:
            return 0;
        }
    }

    // The 2^D cells, as slots: 0 is floor, 1 is floor + 1. In the order of LatticeBlock corners
    template<int D>
    struct FloorCells
    {
        int8_t cells[1 << D][D];

        constexpr FloorCells() : cells{}
        {
            for( int c = 0; c < ( 1 << D ); c++ )
            {
                for( int d = 0; d < D; d++ )
                {
                    cells[c][d] = (int8_t)( c >> d & 1 );
                }
            }
        }
    };

    template<int D>
    static constexpr FloorCells<D> kFloorCells{};

    // The NOISE of a LatticeBlock of cells: the value of a corner is the hash of its cell and its CellPointDirection()
    template<int D>
    struct CellBlockPoints
    {
        static constexpr bool kUsesOffset = false;

        template<typename I>
        FS_FORCEINLINE static I Hash( I seed, I primed )
        {
            return CellHash( seed ^ primed );
        }

        template<typename I, typename F, typename... P>
        FS_FORCEINLINE static std::array<F, D + 2> Corner( I hash, F, P... )
        {
            std::array<F, D + 2> point;
            point[D] = CellPointDirection<D>( hash, point.data() );
            point[D + 1] = FS::Cast<float>( hash );
            return point;
        }
    };

    // Whether to look for the FloorCells in a lattice block, see VisitCellBlock()
#if defined( _MSC_VER ) && !defined( __clang__ ) && !defined( __AVX512F__ )
    // MSVC copies 256 bit registers in two halves, reading them back whole stalls: the lookups measured 1.65x slower in 2D and 1.1x in 3D
    static constexpr bool kUseCellBlock = false;
#else
    static constexpr bool kUseCellBlock = float32v::FeatureFlags & FastSIMD::FeatureFlag::AVX2;
#endif

    // Visits the cells in a table of a LatticeBlock
    template<int TABLE, typename BLOCK, typename V, int D, typename T>
    FS_FORCEINLINE static void VisitBlockTable( const CellQuery<V, D>& in, const CellGrid<D>& grid, BLOCK& block, T& nearest )
    {
        constexpr int kStart = TABLE * BLOCK::kTableCorners, kEnd = std::min( kStart + BLOCK::kTableCorners, 1 << D );

        block.template InitTable<TABLE>();
        FASTNOISE_UNROLL_CELLS
        for( int c = kStart; c < kEnd; c++ )
        {
            auto corner = block.Corner( c );
            int32v hash = FS::Cast<int32_t>( corner[D + 1] );
            VisitPoint( in, GetFeaturePoint( in, grid, kFloorCells<D>.cells[c], hash, corner.data(), corner[D] ), nearest );
        }
    }

    // On uniform grids the FloorCells of all lanes are usually in one lattice block. Then each feature point is only computed once, and the
    // lanes look theirs up. Otherwise nothing is visited and this returns false
    template<size_t... AXIS, typename V, int D, typename T>
    FS_FORCEINLINE static bool VisitCellBlock( std::index_sequence<AXIS...>, const CellQuery<V, D>& in, const CellGrid<D>& grid,
                                               const int32v* cell, T& nearest )
    {
        int32v xOffset;
        if( !IsLatticeBlock( xOffset, in.seed, cell[AXIS]... ) )
        {
            return false;
        }

        using Block = LatticeBlock<CellBlockPoints<D>, float32v, int32v, AXIS...>;
        Block block( in.seed, cell, in.pos, xOffset );
        VisitBlockTable<0>( in, grid, block, nearest );
        if constexpr( Block::kTableCorners < 1 << D )
        {
            VisitBlockTable<1>( in, grid, block, nearest );
        }
        return true;
    }

    // Whether none of the other cells of the 3^D search can have a feature point closer than distance, in any lane. grid has the FloorCells
    // edge: distance on an axis to the closest of the two FloorCells centres. The closest centre of the other cells is edge away on all axes
    // but one, there it is 1 + edge away. That is the axis with the smallest edge
    template<typename T, typename V, int D>
    FS_FORCEINLINE static bool DoFloorCellsSuffice( const CellQuery<V, D>& in, const CellGrid<D>& grid, float32v distance )
    {
        if( in.floorCellsAlwaysSuffice )
        {
            return true;
        }

        float32v minEdge( 1 ), edgeSum( 1 ), edgeSqrSum( 1 );
        for( int d = 0; d < D; d++ )
        {
            float32v pos = T::kAbsolute ? in.pos[d] : float32v( 0 );
            float32v edge = FS::Min( pos - grid.centre[d][0], grid.centre[d][1] - pos );
            minEdge = FS::Min( minEdge, edge );
            edgeSum += edge;
            edgeSqrSum = Fused::FMulAdd( edge, edge, edgeSqrSum );
        }

        // Lower bound of the metric, from the distance of the centre and the radius around it
        float32v radius = MaxPointRadius<T>( in );
        float32v bound( 0 );
        if( in.Metric() == DistanceMetric::LengthSquared || in.Metric() == DistanceMetric::Hybrid )
        {
            bound = FS::Sqrt( Fused::FMulAdd( minEdge, float32v( 2 ), edgeSqrSum ) ) - radius;
            bound *= T::kAbsolute ? FS::Abs( bound ) : bound; // Negative if the radius is larger than the distance of the centre, far from the origin
        }
        if( in.Metric() == DistanceMetric::Manhattan || in.Metric() == DistanceMetric::Hybrid )
        {
            bound += Fused::FNMulAdd( radius, float32v( D == 2 ? kRoot2f : kRoot3f ), edgeSum );
        }
        if( in.Metric() == DistanceMetric::MaxAxis )
        {
            bound = float32v( 1 ) + minEdge - radius;
        }
        if( in.HasSizeJitter() )
        {
            bound *= in.minSizeFactor;
        }
        return AllLanes( distance <= bound * float32v( 1 - 1.f / 4096 ) );
    }

    // Whether to search the FloorCells first, they usually hold the closest point. They rarely hold the next ones too, that is only worth it
    // for the cheapest metric in 3D. Never in 4D: the pruned search visits fewer cells. Not in strict builds: the centres are rounded
    // differently from the other searches, and which search runs depends on the other lanes
    template<typename V, int D>
    static constexpr bool kFloorFirst = FastSIMD::IsRelaxed() && V::kFixed && !V::kMinkowski && ( D == 2 || D == 3 ) &&
        ( V::kCount == 1 || ( D == 3 && V::Is( DistanceMetric::LengthSquared ) ) );

    template<typename V, int D>
    FS_FORCEINLINE static bool ShouldSearchFloorFirst( const CellQuery<V, D>& in )
    {
        if( in.floorCellsAlwaysSuffice )
        {
            return true;
        }

        // Every lane that isn't close to the others is one more chance to need the other cells too. That is only worth it for the many cells
        // of 3D, for one point and not with the loose bound of Manhattan
        constexpr bool kIncoherent = D == 3 && V::kCount == 1 && !V::kSizeJitter && !V::Is( DistanceMetric::Manhattan );
        if( !kIncoherent && !IsCoherent<D>( in.pos ) )
        {
            return false;
        }

        float32v jitter = FS::Abs( in.jitter );
        mask32v usable = ( jitter <= float32v( kCellJitter<D> * 1.001f ) ) & ( jitter > float32v( kMinCellJitter ) );
        if( V::kSizeJitter )
        {
            usable &= in.minSizeFactor > float32v( 0 );
        }
        return AllLanes( usable );
    }

    // Visits the FloorCells, returns whether they are enough
    template<typename V, int D, typename T>
    FS_FORCEINLINE static bool SearchFloorCells( const CellQuery<V, D>& in, T& nearest )
    {
        CellGrid<D> grid;
        int32v cell[D];
        for( int d = 0; d < D; d++ )
        {
            float32v floored = FS::Floor( in.pos[d] );
            cell[d] = FloorToInt( in.pos[d], floored );
            grid.centre[d][0] = T::kAbsolute ? floored : floored - in.pos[d];
            grid.centre[d][1] = grid.centre[d][0] + float32v( 1 );
        }

        bool done = false;
        if constexpr( kUseCellBlock && V::kCount == 1 && !V::kSizeJitter )
        {
            done = VisitCellBlock( std::make_index_sequence<D>{}, in, grid, cell, nearest );
        }
        if( !done )
        {
            for( int d = 0; d < D; d++ )
            {
                int32v seed = d == 0 ? in.seed : int32v( 0 );
                int32v primed = cell[d] * int32v( Primes::Lookup[d] );
                grid.primed[d][0] = primed ^ seed;
                grid.primed[d][1] = ( primed + int32v( Primes::Lookup[d] ) ) ^ seed;
            }
            VisitCells( in, grid, kFloorCells<D>.cells, nearest );
        }
        return DoFloorCellsSuffice<T>( in, grid, nearest.distance[V::kCount - 1] );
    }
}
