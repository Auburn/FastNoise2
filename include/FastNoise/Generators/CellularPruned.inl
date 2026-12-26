#pragma once
#include "CellularCells.inl"

// Searches the 3^D cells around a position: the closest cell centre and its neighbours

namespace FastNoise
{
    // The 3^D cells, as slots of InitNeighbourCells(): 1 is the centre, 0 the near side and 2 the far side
    template<int D>
    struct CellOrder
    {
        static constexpr int kCount = D == 2 ? 9 : ( D == 3 ? 27 : 81 );

        // Shells group the cells that are tested together, by their number of off-centre axes: centre, faces, edges, corners
        // In 2D/3D shell 0 also has the near faces and is visited untested: they can rarely be skipped, and the tests would have to wait for
        // the distance of the centre cell. In 4D they are skipped often enough
        static constexpr bool kNearFacesFirst = D <= 3;

        // CellBounds has a term per axis, or in 4D per pair of axes: fewer to combine for each of the many cells
        static constexpr int kTerms = D == 4 ? 2 : D;
        static constexpr int kTermSlots = D == 4 ? 9 : 3;

        int8_t linear[kCount][D]; // The first axis varies slowest
        int8_t nearest[kCount][D]; // By shell
        int8_t termSlots[kCount][kTerms]; // Nearest order, as slots of the CellBounds terms
        int shellStart[D + 2];
        uint32_t parents[kCount]; // Nearest order: the cells of the previous shell that are off-centre on one axis less. Bit 0 is the first of the shell
        uint32_t floorCells[D + 1]; // Per shell: the FloorCells, they are the cells without a far side slot

        constexpr CellOrder() : linear{}, nearest{}, termSlots{}, shellStart{}, parents{}, floorCells{}
        {
            for( int c = 0; c < kCount; c++ )
            {
                for( int d = D - 1, digits = c; d >= 0; d--, digits /= 3 )
                {
                    linear[c][d] = (int8_t)( digits % 3 );
                }
            }

            int n = 0;
            for( int shell = 0; shell <= D; shell++ )
            {
                shellStart[shell] = n;
                for( int centreAxes = D; centreAxes >= 0; centreAxes-- )
                {
                    for( const auto& cell : linear )
                    {
                        if( Shell( cell ) == shell && CountSlots( cell, 1 ) == centreAxes )
                        {
                            for( int d = 0; d < D; d++ )
                            {
                                nearest[n][d] = cell[d];
                            }
                            for( int t = 0; t < kTerms; t++ )
                            {
                                termSlots[n][t] = D == 4 ? (int8_t)( cell[t * 2 % D] * 3 + cell[( t * 2 + 1 ) % D] ) : cell[t];
                            }
                            floorCells[shell] |= (uint32_t)( CountSlots( cell, 2 ) == 0 ) << ( n - shellStart[shell] );
                            n++;
                        }
                    }
                }
            }
            shellStart[D + 1] = n;

            for( int shell = 1; shell <= D; shell++ )
            {
                for( int c = shellStart[shell]; c < shellStart[shell + 1]; c++ )
                {
                    for( int p = shellStart[shell - 1]; p < shellStart[shell]; p++ )
                    {
                        parents[c] |= (uint32_t)IsParent( nearest[p], nearest[c] ) << ( p - shellStart[shell - 1] );
                    }
                }
            }
        }

        static constexpr int Shell( const int8_t ( &cell )[D] )
        {
            int offCentre = D - CountSlots( cell, 1 );
            return kNearFacesFirst && offCentre == 1 && CountSlots( cell, 0 ) == 1 ? 0 : offCentre;
        }

        static constexpr int CountSlots( const int8_t ( &cell )[D], int slot )
        {
            int count = 0;
            for( int8_t s : cell )
            {
                count += s == slot;
            }
            return count;
        }

        static constexpr bool IsParent( const int8_t ( &parent )[D], const int8_t ( &cell )[D] )
        {
            int different = 0;
            for( int d = 0; d < D; d++ )
            {
                different += parent[d] != cell[d] ? ( parent[d] == 1 ? 1 : D ) : 0;
            }
            return different == 1;
        }
    };

    template<int D>
    static constexpr CellOrder<D> kCellOrder{};

    // Lower bounds of the metric for the feature points: the bound of a cell is the sum of its terms, or with useMax their maximum
    template<int D, typename F = float32v>
    struct CellBounds
    {
        using Order = CellOrder<D>;

        F terms[Order::kTerms][Order::kTermSlots];
        F ballRadius; // LengthSquared: the terms add up to the squared distance of the centre, the feature point is in a ball around it

        FS_FORCEINLINE F OfCell( int cell, bool useMax ) const
        {
            const auto& slots = kCellOrder<D>.termSlots[cell];
            F bound = terms[0][slots[0]];
            for( int t = 1; t < Order::kTerms; t++ )
            {
                bound = Combine( bound, terms[t][slots[t]], useMax );
            }
            return bound;
        }

        FS_FORCEINLINE static F Combine( F a, F b, bool useMax )
        {
            return useMax ? FS::Max( a, b ) : a + b;
        }
    };

    FS_FORCEINLINE static bool UseMaxBound( DistanceMetric metric )
    {
        return metric == DistanceMetric::MaxAxis || metric == DistanceMetric::Minkowski;
    }

    // absolutePos: the searched position if grid has absolute centres, otherwise nullptr. radius: see MaxPointRadius()
    // LENGTH_SQUARED: a version for the most common metric
    // Out of line, inlined into every kernel it adds 12% to the library. Don't make it FS_VECTORCALL: with this many vector arguments that has
    // made clang-cl 23 miscompile the 4D callers, they picked wrong cells
    template<bool LENGTH_SQUARED, int D>
    FS_NEVERINLINE static void InitCellBounds( CellBounds<D>& bounds, const CellGrid<D>& grid, const float32v* absolutePos, float32v radius,
                                               float32v minSizeFactor, DistanceMetric metric, float32v minkowskiP )
    {
        if( LENGTH_SQUARED )
        {
            metric = DistanceMetric::LengthSquared;
        }

        // Slack for the maths of the metric. Minkowski's root has an approximate reciprocal of P, up to ~1e-3 relative error for P in [0.25, 8]
        float32v scale = minSizeFactor * float32v( metric == DistanceMetric::Minkowski ? 1 - 1.f / 64 : 1 - 1.f / 1024 );

        float32v axis[D][3];
        for( int d = 0; d < D; d++ )
        {
            for( int slot = 0; slot < 3; slot++ )
            {
                float32v centreOffset = absolutePos ? grid.centre[d][slot] - absolutePos[d] : grid.centre[d][slot];
                float32v term;
                if( metric == DistanceMetric::LengthSquared )
                {
                    term = centreOffset * centreOffset * minSizeFactor;
                }
                else
                {
                    term = FS::Max( FS::Abs( centreOffset ) - radius, float32v( 0 ) );
                    if( metric == DistanceMetric::Hybrid )
                    {
                        term = Fused::FMulAdd( term, term, term );
                    }
                    term *= scale;
                    if( IsMinkowskiSum( metric ) )
                    {
                        // Bounds above the largest sum would skip cells while the distance to beat is still infinite
                        term = FS::Min( MinkowskiPow( metric, term, minkowskiP ), float32v( kMinkowskiSumMax / 4 ) );
                    }
                }
                axis[d][slot] = term;
            }
        }
        bounds.ballRadius = radius * FS::Sqrt( minSizeFactor );

        for( int t = 0; t < CellOrder<D>::kTerms; t++ )
        {
            for( int slot = 0; slot < CellOrder<D>::kTermSlots; slot++ )
            {
                if constexpr( D == 4 ) bounds.terms[t][slot] = bounds.Combine( axis[t * 2][slot / 3], axis[t * 2 + 1][slot % 3], UseMaxBound( metric ) );
                else bounds.terms[t][slot] = axis[t][slot];
            }
        }
    }

    // P is in [0.25, 8] in every lane. For other P Pow is too inaccurate for bounds, and its results are often equal: comparing the sums of
    // |d|^P would pick other cells than comparing their roots
    FS_FORCEINLINE static bool IsMinkowskiPAccurate( float32v minkowskiP )
    {
        return AllLanes( FS::Abs( minkowskiP - float32v( 4.125f ) ) <= float32v( 3.875f ) );
    }

    // Whether the bounds are valid and likely to skip cells. If not all cells are visited, in linear order: it decides ties
    template<typename V, int D>
    FS_FORCEINLINE static bool ShouldPrune( const CellQuery<V, D>& in )
    {
        if( !FastSIMD::IsRelaxed() ) // Strict builds are exact: which cell wins a tie must not depend on the other lanes
        {
            return false;
        }
        if( in.Metric() == DistanceMetric::Minkowski && !IsMinkowskiPAccurate( in.minkowskiP ) )
        {
            return false;
        }
        if( in.HasSizeJitter() && !AllLanes( in.minSizeFactor >= float32v( 0 ) ) ) // Negative distances
        {
            return false;
        }
        if( !AllLanes( FS::Abs( in.jitter ) > float32v( kMinCellJitter ) ) )
        {
            return false;
        }

        // In 2D/3D lanes that aren't close together rarely all skip a cell if they need more than 3 points or have a larger grid jitter than 1
        return D == 4 || IsCoherent<D>( in.pos ) || ( in.Last() <= 2 && AllLanes( FS::Abs( in.jitter ) <= float32v( kCellJitter<D> * 1.001f ) ) );
    }

    // Searches the cells from near to far, without those that can't have one of the closest feature points in any lane
    // floorCellsDone: the FloorCells are already visited
    template<typename V, int D, typename T>
    FS_FORCEINLINE static void PrunedSearch( const CellQuery<V, D>& in, T& nearest, bool floorCellsDone )
    {
        const CellOrder<D>& order = kCellOrder<D>;
        bool prune = floorCellsDone || ShouldPrune( in );

        CellGrid<D> grid;
        InitNeighbourCells<T>( in, grid, prune );

        // Bounds of a sum need Pow for every term. In 2D they are for the rooted distance instead: the roots of 2 thresholds cost less
        bool boundRoot = D == 2 && V::kMinkowski && in.Metric() != DistanceMetric::Minkowski;
        DistanceMetric boundMetric = boundRoot ? DistanceMetric::Minkowski : in.Metric();
        CellBounds<D> bounds;
        if( prune )
        {
            InitCellBounds<V::Is( DistanceMetric::LengthSquared )>( bounds, grid, T::kAbsolute ? in.pos : nullptr, MaxPointRadius<T>( in ),
                                                                    in.minSizeFactor, boundMetric, in.minkowskiP );
        }

        // Cells are bits, bit 0 is the first of the shell
        uint32_t visitPrevious = 0;
        for( int shell = 0; shell <= D; shell++ )
        {
            int start = order.shellStart[shell], count = order.shellStart[shell + 1] - start;
            uint32_t done = floorCellsDone ? order.floorCells[shell] : 0;
            uint32_t visit = ~0u >> ( 32 - count );

            // Shell by shell: testing a cell right before its visit would wait for the distance of the previous cell
            if( prune && shell > 0 )
            {
                // Bounds grow with every step away from the centre: a cell is skipped untested if one of its parents was skipped, and the
                // search is over when a whole shell was. Except after the far faces with kNearFacesFirst, edges can have near faces only
                if( !visitPrevious && ( shell > 2 || !order.kNearFacesFirst ) )
                {
                    break;
                }

                float32v threshold = ValueAt( nearest.distance, in.Last() );
                if( in.Metric() == DistanceMetric::LengthSquared )
                {
                    float32v reach = FS::Sqrt( threshold ) + bounds.ballRadius;
                    threshold = reach * reach * float32v( 1 + 1.f / 1024 );
                }
                else if( boundRoot )
                {
                    // Not for infinite distances: Pow saturates, so the root would be less than the bounds of far cells
                    threshold = FS::Select( threshold <= float32v( kMinkowskiSumMax ), MinkowskiRoot( threshold, in.minkowskiP ), threshold );
                }

                visit = done;
                for( int c = 0; c < count; c++ )
                {
                    if( !( done >> c & 1 ) && !( order.parents[start + c] & ~visitPrevious ) )
                    {
                        visit |= (uint32_t)!AllLanes( bounds.OfCell( start + c, UseMaxBound( boundMetric ) ) >= threshold ) << c;
                    }
                }
            }
            visitPrevious = visit;

            const auto* cell = ( prune ? order.nearest : order.linear ) + start;
            for( uint32_t todo = visit & ~done; todo; todo >>= 1, cell++ )
            {
                if( todo & 1 )
                {
                    VisitPoint( in, GetFeaturePoint( in, grid, *cell ), nearest );
                }
            }
        }
    }

    // Searches all of the 3x3 cells: skipping some is only worth it for metrics that use Pow
    // floorCellsDone: without the FloorCells, that leaves the cells with a far side slot
    template<typename V, typename T>
    FS_FORCEINLINE static void PlainSearch2D( const CellQuery<V, 2>& in, T& nearest, bool floorCellsDone )
    {
        static constexpr int8_t kFarCells[][2] = { { 2, 0 }, { 2, 1 }, { 0, 2 }, { 1, 2 }, { 2, 2 } };

        CellGrid<2> grid;
        if( floorCellsDone )
        {
            InitNeighbourCells<T>( in, grid, true );
            VisitCells( in, grid, kFarCells, nearest );
        }
        else
        {
            InitNeighbourCells<T>( in, grid, false );
            VisitCells( in, grid, kCellOrder<2>.linear, nearest );
        }
    }
}
