#pragma once
#include <type_traits>
#include <utility>

#include "Gradient.inl"

// The Simplex lattice walks, shared by the noise and the domain warp nodes.
// SumSimplexVertices<SUM> and SumSuperSimplexVertices<SUM>( seed, position... ) call sum( hash key, falloff, offset per axis... ) for
// every lattice point in range of the position and return sum.value. SUM is a functor that adds up what the node needs.
// Not the functor itself: that would be built in the caller's memory, and the sums with it (up to 1.2x slower for 4D warps).
// The 3D and 4D walks are too large to inline: MSVC would optimise them again in every function around them, which takes minutes on
// AVX512. They aren't static either, clang inlines a static function that has one caller

namespace FastNoise
{
    // Sum of the scaled positions for the skew. MSVC 19.5x (VS 2026) /fp:fast miscompiles k * ( x * f + y * f + z * f ) on 2x wide
    // registers: it factors f out of the sum but leaves it on z. Summing the last terms first avoids it
    template<typename... F>
    FS_FORCEINLINE static auto SkewSum( F... pos )
    {
#if defined( _MSC_VER ) && !defined( __clang__ ) && _MSC_VER >= 1950
        return ( pos + ... );
#else
        return ( ... + pos );
#endif
    }

    // Lattice skew and unskew factors per dimension count. In 3D the unskew also reflects the lattice, it then has short constants
    template<size_t N>
    static constexpr double kLatticeSkew = N == 2 ? kSkew2 : N == 3 ? 1.0 / 3.0 : kSkew4;
    template<size_t N>
    static constexpr double kLatticeUnskew = N == 2 ? -1.0 / ( kRoot3 + 3.0 ) : N == 3 ? -1.0 / 2.0 : -1.0 / ( kRoot5 + 5.0 );

    template<typename F>
    FS_FORCEINLINE static F Pow4( F a )
    {
        a *= a;
        return a * a;
    }

    // Unit cell of the skewed lattice that contains a sample
    template<size_t N, typename F, typename I>
    struct LatticeCell
    {
        F d[N]; // Skewed offset of the sample from the cell's base point
        I primed[N]; // Primed coordinates of the base point
    };

    template<typename I, typename F, size_t N, size_t... AXIS>
    FS_FORCEINLINE static LatticeCell<N, F, I> FindLatticeCell( const F (&pos)[N], std::index_sequence<AXIS...> )
    {
        F skewDelta = F( kLatticeSkew<N> ) * SkewSum( pos[AXIS]... );

        F skewed[N] = { ( pos[AXIS] + skewDelta )... };
        F base[N] = { FS::Floor( skewed[AXIS] )... };

        return { { ( skewed[AXIS] - base[AXIS] )... }, { ( FloorToInt( skewed[AXIS], base[AXIS] ) * I( Primes::Lookup[AXIS] ) )... } };
    }

    // SuperSimplex sums the closest lattice point and its neighbours. A neighbour moves a subset of the axes by one lattice step,
    // all forwards or all backwards. Axis subsets are bit masks, bit 0 = x
    template<size_t N, typename F, typename I>
    struct SuperSimplexStar
    {
        F d[N], dSum; // Offset from the closest lattice point
        F normal[N], normalSum; // The sum over a neighbour's moved axes is positive if it is forwards
        F falloff, falloffNear, falloffFar; // Half the falloff, minus half the squared distance to the near and far neighbours
        I key, stepForward[N], stepBackward[N]; // Hash key of the closest lattice point, and the xor that moves it along each axis
    };

    template<size_t N, typename F, typename I, size_t... AXIS>
    FS_FORCEINLINE static void InitSuperSimplexStar( SuperSimplexStar<N, F, I>& star, I seed, const LatticeCell<N, F, I>& closest, std::index_sequence<AXIS...> )
    {
        star.key = ( seed ^ ... ^ closest.primed[AXIS] );
        ( ( star.stepForward[AXIS] = closest.primed[AXIS] ^ ( closest.primed[AXIS] + I( Primes::Lookup[AXIS] ) ) ), ... );
        ( ( star.stepBackward[AXIS] = closest.primed[AXIS] ^ ( closest.primed[AXIS] - I( Primes::Lookup[AXIS] ) ) ), ... );

        F skewedSum = ( ... + closest.d[AXIS] );
        F normalDelta = F( -1.0 / ( N + 1 ) ) * skewedSum; // Double unskew, dot products with skewed vectors then give the unskewed result
        ( ( star.normal[AXIS] = closest.d[AXIS] + normalDelta ), ... );
        star.normalSum = -normalDelta;

        F unskewDelta = F( kLatticeUnskew<N> ) * skewedSum;
        ( ( star.d[AXIS] = closest.d[AXIS] + unskewDelta ), ... );
        star.dSum = F( 1 + N * kLatticeUnskew<N> ) * skewedSum;

        constexpr double kNearDistanceSquared = N / ( N + 1.0 ), kFarDistanceSquared = 2 * ( N - 1 ) / ( N + 1.0 );
        F falloff( kNearDistanceSquared ); // The falloff reaches 0 at the near neighbours
        ( ( falloff = Fused::FNMulAdd( star.d[AXIS], star.d[AXIS], falloff ) ), ... );
        star.falloff = falloff * F( 0.5f );
        star.falloffNear = star.falloff - F( kNearDistanceSquared * 0.5 );
        star.falloffFar = star.falloff - F( kFarDistanceSquared * 0.5 );
    }

    template<int AXES, typename F>
    FS_FORCEINLINE static F SumAxes( const F* values )
    {
        if constexpr( AXES == 0 ) return F( 0 );
        else if constexpr( AXES == 1 ) return values[0];
        else if constexpr( AXES & 1 ) return values[0] + SumAxes<( AXES >> 1 )>( values + 1 );
        else return SumAxes<( AXES >> 1 )>( values + 1 );
    }

    // Visits the neighbour that moves the axes in AXES
    template<int AXES, size_t N, typename F, typename I, typename SUM, size_t... AXIS>
    FS_FORCEINLINE static void VisitSuperSimplexNeighbour( const SuperSimplexStar<N, F, I>& star, SUM& sum, std::index_sequence<AXIS...> )
    {
        constexpr int kMoved = ( ( AXES >> AXIS & 1 ) + ... );
        constexpr int kFixedAxes = ( 1 << N ) - 1 - AXES;
        constexpr double kFixedOffset = kMoved * kLatticeUnskew<N>;
        constexpr double kMovedOffset = kFixedOffset + 1;

        // The neighbour is at kMovedOffset on the moved axes and kFixedOffset on the others, negated if it is backwards.
        // Sums over the moved axes come from the sum of every axis if fewer axes are fixed than moved
        constexpr bool kSumMoved = kMoved * 2 <= (int)N;
        F signValue = kSumMoved ? SumAxes<AXES>( star.normal ) : star.normalSum - SumAxes<kFixedAxes>( star.normal );
        F dotOffset = kSumMoved ?
            F( kFixedOffset ) * star.dSum + SumAxes<AXES>( star.d ) :
            F( kMovedOffset ) * star.dSum - SumAxes<kFixedAxes>( star.d );

        // Near neighbours move one or all axes. The others are rarely in range, skip them if they aren't for any point. Not for the 3D
        // noise on ARM: they are cheap there, the checks made fractals and random positions 2% slower on an Apple M1 Pro
        constexpr bool kNear = kMoved == 1 || kMoved == N;
        constexpr bool kCheap = N == 3 && ( F::FeatureFlags & FastSIMD::FeatureFlag::ARM ) && std::is_same_v<decltype( sum.value ), F>;
        F sign = signValue & FS::Cast<float>( I( 1 << 31 ) );
        F falloff = FS::Max( ( kNear ? star.falloffNear : star.falloffFar ) + ( dotOffset ^ sign ), F( 0 ) );

        if( kNear || kCheap || FS::AnyMask( falloff != F( 0 ) ) )
        {
            I step( 0 );
            ( ( step ^= AXES >> AXIS & 1 ? FS::SelectHighBit( signValue, star.stepBackward[AXIS], star.stepForward[AXIS] ) : I( 0 ) ), ... );

            F fixedOffset = F( kFixedOffset ) ^ sign;
            F movedOffset = kMovedOffset == 0 ? F( 0 ) : F( kMovedOffset ) ^ sign;
            sum( star.key ^ step, Pow4( falloff ), ( star.d[AXIS] - ( AXES >> AXIS & 1 ? movedOffset : fixedOffset ) )... );
        }
    }

    // Visits the closest lattice point, then its neighbours: from the one that moves every axis to the one that only moves x.
    // FIXED_AXES counts up through the subsets of axes that stay
    template<size_t N, typename F, typename I, typename SUM, size_t... AXIS, int... FIXED_AXES>
    FS_FORCEINLINE static void SumStarVertices( I seed, const LatticeCell<N, F, I>& closest, SUM& sum, std::index_sequence<AXIS...> axis, std::integer_sequence<int, FIXED_AXES...> )
    {
        SuperSimplexStar<N, F, I> star;
        InitSuperSimplexStar( star, seed, closest, axis );

        sum( star.key, Pow4( star.falloff ), star.d[AXIS]... );
        ( VisitSuperSimplexNeighbour<( 1 << N ) - 1 - FIXED_AXES>( star, sum, axis ), ... );
    }

    // Moves the cell base to its closest lattice point, axes has a bit set for each axis to move
    template<size_t N, typename F, typename I, size_t... AXIS>
    FS_FORCEINLINE static void MoveLatticeCell( LatticeCell<N, F, I>& cell, I axes, std::index_sequence<AXIS...> )
    {
        typename F::MaskType move[N] = { ( ( axes & I( 1 << AXIS ) ) != I( 0 ) )... };

        ( ( cell.primed[AXIS] = FS::MaskedAdd( move[AXIS], cell.primed[AXIS], I( Primes::Lookup[AXIS] ) ) ), ... );
        ( ( cell.d[AXIS] = FS::MaskedDecrement( move[AXIS], cell.d[AXIS] ) ), ... );
    }

    template<typename F, typename I>
    FS_FORCEINLINE static void ConsiderVertex( F& maxScore, I& maxAxes, F score, I axes )
    {
        maxAxes = FS::Select( score > maxScore, axes, maxAxes );
        maxScore = FS::Max( maxScore, score );
    }

    template<typename SUM, typename I, typename F>
    FS_FORCEINLINE static auto SumSuperSimplexVertices( I seed, F x, F y )
    {
        SUM sum;
        constexpr double kUnskew = kLatticeUnskew<2>;
        constexpr double kFalloffRadiusSquared = 2.0 / 3.0;

        auto cell = FindLatticeCell<I>( { x, y }, std::make_index_sequence<2>{} );
        auto [dxSkewed, dySkewed] = cell.d;
        auto [xPrimed, yPrimed] = cell.primed;

        auto forwardXY = dxSkewed + dySkewed > F( 1.0f );
        F boundaryXY = FS::Masked( forwardXY, F( -1.0f ) );
        auto forwardX = Fused::FMulAdd( dxSkewed, F( -2.0f ), dySkewed ) < boundaryXY;
        auto forwardY = Fused::FMulAdd( dySkewed, F( -2.0f ), dxSkewed ) < boundaryXY;

        F unskewDelta = F( kUnskew ) * ( dxSkewed + dySkewed );
        F dxBase = dxSkewed + unskewDelta;
        F dyBase = dySkewed + unskewDelta;

        // Vertex <0, 0>
        F falloffBase0 = Fused::FNMulAdd( dxBase, dxBase, Fused::FNMulAdd( dyBase, dyBase, F( kFalloffRadiusSquared ) ) );
        sum( seed ^ xPrimed ^ yPrimed, Pow4( falloffBase0 ), dxBase, dyBase );

        // Vertex <1, 1>
        F falloffBase1 = Fused::FMulAdd( unskewDelta, F( -4.0 * ( kRoot3 + 2.0 ) / ( kRoot3 + 3.0 ) ), falloffBase0 - F( kFalloffRadiusSquared ) );
        sum( seed ^ ( xPrimed + I( Primes::X ) ) ^ ( yPrimed + I( Primes::Y ) ), Pow4( falloffBase1 ), dxBase - F( 2 * kUnskew + 1 ), dyBase - F( 2 * kUnskew + 1 ) );

        F xyDelta = FS::Select( forwardXY, F( kUnskew + 1 ), F( -kUnskew ) );
        dxBase -= xyDelta;
        dyBase -= xyDelta;

        // Vertex <1, 0> or <-1, 0> or <1, 2>
        {
            I key = seed
                ^ FS::InvMaskedSub( forwardXY, FS::MaskedAdd( forwardX, xPrimed, I( Primes::X * 2 ) ), I( Primes::X ) )
                ^ FS::MaskedAdd( forwardXY, yPrimed, I( Primes::Y ) );
            F dx = dxBase - FS::Select( forwardX, F( 1 + 2 * kUnskew ), F( -1 ) );
            F dy = FS::MaskedSub( forwardX, dyBase, F( 2 * kUnskew ) );
            F falloff = FS::Max( Fused::FNMulAdd( dx, dx, Fused::FNMulAdd( dy, dy, F( kFalloffRadiusSquared ) ) ), F( 0 ) );
            sum( key, Pow4( falloff ), dx, dy );
        }

        // Vertex <0, 1> or <0, -1> or <2, 1>
        {
            I key = seed
                ^ FS::MaskedAdd( forwardXY, xPrimed, I( Primes::X ) )
                ^ FS::InvMaskedSub( forwardXY, FS::MaskedAdd( forwardY, yPrimed, I( (int32_t)( Primes::Y * 2LL ) ) ), I( Primes::Y ) );
            F dx = FS::MaskedSub( forwardY, dxBase, F( 2 * kUnskew ) );
            F dy = dyBase - FS::Select( forwardY, F( 1 + 2 * kUnskew ), F( -1 ) );
            F falloff = FS::Max( Fused::FNMulAdd( dx, dx, Fused::FNMulAdd( dy, dy, F( kFalloffRadiusSquared ) ) ), F( 0 ) );
            sum( key, Pow4( falloff ), dx, dy );
        }
        return sum.value;
    }

    // In 3D and 4D find the lattice point closest to the sample, then visit it and its neighbours
    template<typename SUM, typename I, typename F>
    auto FS_VECTORCALL SumSuperSimplexVertices( I seed, F x, F y, F z )
    {
        SUM sum;
        std::make_index_sequence<3> axis;
        auto cell = FindLatticeCell<I>( { x, y, z }, axis );

        // Perform a double unskew to get the vector whose dot product with skewed vectors produces the unskewed result.
        F twiceUnskewDelta = F( -1.0 / 4.0 ) * ( cell.d[0] + cell.d[1] + cell.d[2] );
        F xNormal = cell.d[0] + twiceUnskewDelta;
        F yNormal = cell.d[1] + twiceUnskewDelta;
        F zNormal = cell.d[2] + twiceUnskewDelta;
        F xyzNormal = -twiceUnskewDelta; // xNormal + yNormal + zNormal

        // Using those, compare scores to determine which vertex is closest.
        F maxScore = F( 0.375f );
        I moveAxes = FS::Masked( xyzNormal > maxScore, I( -1 ) );
        maxScore = FS::Max( maxScore, xyzNormal );
        ConsiderVertex( maxScore, moveAxes, xNormal, I( 0b001 ) );
        ConsiderVertex( maxScore, moveAxes, yNormal, I( 0b010 ) );
        ConsiderVertex( maxScore, moveAxes, zNormal, I( 0b100 ) );
        maxScore += F( 0.125f ) - xyzNormal;
        ConsiderVertex( maxScore, moveAxes, -zNormal, I( 0b011 ) );
        ConsiderVertex( maxScore, moveAxes, -yNormal, I( 0b101 ) );
        ConsiderVertex( maxScore, moveAxes, -xNormal, I( 0b110 ) );

        MoveLatticeCell( cell, moveAxes, axis );
        SumStarVertices( seed, cell, sum, axis, std::make_integer_sequence<int, 0b111>() );
        return sum.value;
    }

    // The 4D walk has more live values than there are registers, but evaluating each native half of float32v separately measured
    // slower on every feature set: the two independent halves overlap better than the spills cost
    template<typename SUM, typename I, typename F>
    auto FS_VECTORCALL SumSuperSimplexVertices( I seed, F x, F y, F z, F w )
    {
        SUM sum;
        std::make_index_sequence<4> axis;
        auto cell = FindLatticeCell<I>( { x, y, z, w }, axis );

        // Perform a double unskew to get the vector whose dot product with skewed vectors produces the unskewed result.
        F twiceUnskewDelta = F( -1.0 / 5.0 ) * ( cell.d[0] + cell.d[1] + cell.d[2] + cell.d[3] );
        F xNormal = cell.d[0] + twiceUnskewDelta;
        F yNormal = cell.d[1] + twiceUnskewDelta;
        F zNormal = cell.d[2] + twiceUnskewDelta;
        F wNormal = cell.d[3] + twiceUnskewDelta;
        F xyzwNormal = -twiceUnskewDelta; // xNormal + yNormal + zNormal + wNormal

        // Using those, compare scores to determine which vertex is closest.
        // Candidates sharing a score offset are first reduced in independent pairs to shorten the dependency chain,
        // max and "first strictly greater candidate wins" are associative so the result is unchanged
        F maxScore = F( 0.6f ) - xyzwNormal;
        I moveAxes = FS::Masked( F( 0.2f ) > maxScore, I( -1 ) );
        maxScore = FS::Max( maxScore, F( 0.2f ) );

        F maxScore3A = -wNormal;
        I moveAxes3A = I( 0b0111 );
        ConsiderVertex( maxScore3A, moveAxes3A, -zNormal, I( 0b1011 ) );
        F maxScore3B = -yNormal;
        I moveAxes3B = I( 0b1101 );
        ConsiderVertex( maxScore3B, moveAxes3B, -xNormal, I( 0b1110 ) );
        ConsiderVertex( maxScore, moveAxes, maxScore3A, moveAxes3A );
        ConsiderVertex( maxScore, moveAxes, maxScore3B, moveAxes3B );

        F maxScore1A = xNormal;
        I moveAxes1A = I( 0b0001 );
        ConsiderVertex( maxScore1A, moveAxes1A, yNormal, I( 0b0010 ) );
        F maxScore1B = zNormal;
        I moveAxes1B = I( 0b0100 );
        ConsiderVertex( maxScore1B, moveAxes1B, wNormal, I( 0b1000 ) );
        ConsiderVertex( maxScore1A, moveAxes1A, maxScore1B, moveAxes1B );

        F maxScore2X = yNormal;
        I moveAxes2X = I( 0b0011 );
        ConsiderVertex( maxScore2X, moveAxes2X, zNormal, I( 0b0101 ) );
        ConsiderVertex( maxScore2X, moveAxes2X, wNormal, I( 0b1001 ) );

        F maxScore2W = yNormal;
        I moveAxes2W = I( 0b1010 );
        ConsiderVertex( maxScore2W, moveAxes2W, zNormal, I( 0b1100 ) );

        maxScore += xyzwNormal - F( 0.2f );
        ConsiderVertex( maxScore, moveAxes, maxScore1A, moveAxes1A );
        maxScore += F( 0.2f ) - xNormal;
        ConsiderVertex( maxScore, moveAxes, maxScore2X, moveAxes2X );
        maxScore += xNormal;
        ConsiderVertex( maxScore, moveAxes, yNormal + zNormal, I( 0b0110 ) );
        maxScore -= wNormal;
        ConsiderVertex( maxScore, moveAxes, maxScore2W, moveAxes2W );

        MoveLatticeCell( cell, moveAxes, axis );
        SumStarVertices( seed, cell, sum, axis, std::make_integer_sequence<int, 0b1111>() );
        return sum.value;
    }

    template<typename SUM, typename I, typename F>
    FS_FORCEINLINE static auto SumSimplexVertices( I seed, F x, F y )
    {
        SUM sum;
        constexpr double kUnskew = kLatticeUnskew<2>;
        constexpr double kFalloffRadiusSquared = 0.5;

        auto cell = FindLatticeCell<I>( { x, y }, std::make_index_sequence<2>{} );
        auto [dxSkewed, dySkewed] = cell.d;
        auto [xPrimed, yPrimed] = cell.primed;

        auto xGreaterEqualY = dxSkewed >= dySkewed;

        I xStep = xPrimed ^ ( xPrimed + I( Primes::X ) );
        I yStep = yPrimed ^ ( yPrimed + I( Primes::Y ) );
        I key0 = seed ^ xPrimed ^ yPrimed;
        I key1 = key0 ^ FS::Select( xGreaterEqualY, xStep, yStep );
        I key2 = key0 ^ xStep ^ yStep;

        F unskewDelta = F( kUnskew ) * ( dxSkewed + dySkewed );
        F dx0 = dxSkewed + unskewDelta;
        F dy0 = dySkewed + unskewDelta;
        F dx1 = FS::MaskedIncrement( ~xGreaterEqualY, dx0 ) - F( kUnskew + 1 );
        F dy1 = FS::MaskedIncrement( xGreaterEqualY, dy0 ) - F( kUnskew + 1 );
        F dx2 = dx0 - F( kUnskew * 2 + 1 );
        F dy2 = dy0 - F( kUnskew * 2 + 1 );

        F falloff0 = Fused::FNMulAdd( dx0, dx0, Fused::FNMulAdd( dy0, dy0, F( kFalloffRadiusSquared ) ) );
        F falloff1 = Fused::FNMulAdd( dx1, dx1, Fused::FNMulAdd( dy1, dy1, F( kFalloffRadiusSquared ) ) );
        F falloff2 = falloff0 + Fused::FMulAdd( unskewDelta, F( -4.0 * ( kRoot3 + 2.0 ) / ( kRoot3 + 3.0 ) ), F( -2.0 / 3.0 ) );

        falloff0 = Pow4( FS::Max( falloff0, F( 0 ) ) );
        falloff1 = Pow4( FS::Max( falloff1, F( 0 ) ) );
        falloff2 = Pow4( FS::Max( falloff2, F( 0 ) ) );

        sum( key2, falloff2, dx2, dy2 );
        sum( key1, falloff1, dx1, dy1 );
        sum( key0, falloff0, dx0, dy0 );
        return sum.value;
    }

    template<typename SUM, typename I, typename F>
    auto FS_VECTORCALL SumSimplexVertices( I seed, F x, F y, F z )
    {
        SUM sum;
        constexpr double kFalloffRadiusSquared = 0.6;

        auto cell = FindLatticeCell<I>( { x, y, z }, std::make_index_sequence<3>{} );
        auto [dxSkewed, dySkewed, dzSkewed] = cell.d;
        auto [xPrimed, yPrimed, zPrimed] = cell.primed;

        auto xGreaterEqualY = dxSkewed >= dySkewed;
        auto yGreaterEqualZ = dySkewed >= dzSkewed;
        auto xGreaterEqualZ = dxSkewed >= dzSkewed;

        // Vertex 1 moves only the largest axis, vertex 2 all but the smallest
        auto xLargest = xGreaterEqualY & xGreaterEqualZ;
        auto yLargest = FS::BitwiseAndNot( yGreaterEqualZ, xGreaterEqualY );
        auto zNotLargest = xGreaterEqualZ | yGreaterEqualZ;
        auto xNotSmallest = xGreaterEqualY | xGreaterEqualZ;
        auto ySmallest = FS::BitwiseAndNot( xGreaterEqualY, yGreaterEqualZ );
        auto zSmallest = xGreaterEqualZ & yGreaterEqualZ;

        I xStep = xPrimed ^ ( xPrimed + I( Primes::X ) );
        I yStep = yPrimed ^ ( yPrimed + I( Primes::Y ) );
        I zStep = zPrimed ^ ( zPrimed + I( Primes::Z ) );
        I key0 = seed ^ xPrimed ^ yPrimed ^ zPrimed;
        I key3 = key0 ^ xStep ^ yStep ^ zStep;
        I key1 = key0 ^ FS::Select( xLargest, xStep, FS::Select( yLargest, yStep, zStep ) );
        I key2 = key3 ^ FS::Select( ySmallest, yStep, FS::Select( zSmallest, zStep, xStep ) );

        // The unskew is -1/2: vertex 1 offsets fixed axes by -1/2 and the moved one by 1/2, vertex 2 fixed ones by -1 and moved ones by 0,
        // vertex 3 all by -1/2
        F unskewDelta = F( kLatticeUnskew<3> ) * ( dxSkewed + dySkewed + dzSkewed );
        F dx0 = dxSkewed + unskewDelta;
        F dy0 = dySkewed + unskewDelta;
        F dz0 = dzSkewed + unskewDelta;
        F dx3 = dx0 + F( 0.5f );
        F dy3 = dy0 + F( 0.5f );
        F dz3 = dz0 + F( 0.5f );
        F dx1 = FS::MaskedSub( xLargest, dx3, F( 1 ) );
        F dy1 = FS::MaskedSub( yLargest, dy3, F( 1 ) );
        F dz1 = FS::InvMaskedSub( zNotLargest, dz3, F( 1 ) );
        F dx2 = FS::MaskedIncrement( ~xNotSmallest, dx0 );
        F dy2 = FS::MaskedIncrement( ySmallest, dy0 );
        F dz2 = FS::MaskedIncrement( zSmallest, dz0 );

        F falloff0 = Fused::FNMulAdd( dz0, dz0, Fused::FNMulAdd( dy0, dy0, Fused::FNMulAdd( dx0, dx0, F( kFalloffRadiusSquared ) ) ) );
        F falloff1 = Fused::FNMulAdd( dz1, dz1, Fused::FNMulAdd( dy1, dy1, Fused::FNMulAdd( dx1, dx1, F( kFalloffRadiusSquared ) ) ) );
        F falloff2 = Fused::FNMulAdd( dz2, dz2, Fused::FNMulAdd( dy2, dy2, Fused::FNMulAdd( dx2, dx2, F( kFalloffRadiusSquared ) ) ) );
        F falloff3 = falloff0 - ( unskewDelta + F( 3.0 / 4.0 ) );

        falloff0 = Pow4( FS::Max( falloff0, F( 0 ) ) );
        falloff1 = Pow4( FS::Max( falloff1, F( 0 ) ) );
        falloff2 = Pow4( FS::Max( falloff2, F( 0 ) ) );
        falloff3 = Pow4( FS::Max( falloff3, F( 0 ) ) );

        sum( key0, falloff0, dx0, dy0, dz0 );
        sum( key1, falloff1, dx1, dy1, dz1 );
        sum( key2, falloff2, dx2, dy2, dz2 );
        sum( key3, falloff3, dx3, dy3, dz3 );
        return sum.value;
    }

    // The Simplex 4D vertex that moves the MOVED axes with the highest ranks. Evaluating each vertex in one go keeps fewer offsets
    // and masks live at once, mostly helps SSE where float32v only has 8 registers
    template<int MOVED, typename F, typename I, typename SUM, size_t... AXIS>
    FS_FORCEINLINE static void RankedSimplexVertex( SUM& sum, I key, const I (&step)[4], const I (&rank)[4], const F (&d0)[4], std::index_sequence<AXIS...> )
    {
        typename F::MaskType moved[4] = { ( rank[AXIS] > I( 3 - MOVED ) )... };
        constexpr double kFixedOffset = MOVED * kLatticeUnskew<4>;
        F d[4] = { ( d0[AXIS] - FS::Select( moved[AXIS], F( kFixedOffset + 1 ), F( kFixedOffset ) ) )... };

        F falloff( 0.6 );
        ( ( falloff = Fused::FNMulAdd( d[AXIS], d[AXIS], falloff ) ), ... );

        sum( ( key ^ ... ^ FS::Masked( moved[AXIS], step[AXIS] ) ), Pow4( FS::Max( falloff, F( 0 ) ) ), d[AXIS]... );
    }

    template<typename SUM, typename I, typename F>
    auto FS_VECTORCALL SumSimplexVertices( I seed, F x, F y, F z, F w )
    {
        SUM sum;
        constexpr double kUnskew = kLatticeUnskew<4>;

        std::make_index_sequence<4> axis;
        auto cell = FindLatticeCell<I>( { x, y, z, w }, axis );
        auto [xPrimed, yPrimed, zPrimed, wPrimed] = cell.primed;

        F unskewDelta = F( kUnskew ) * ( cell.d[0] + cell.d[1] + cell.d[2] + cell.d[3] );
        F d0[4] = { cell.d[0] + unskewDelta, cell.d[1] + unskewDelta, cell.d[2] + unskewDelta, cell.d[3] + unskewDelta };
        auto [dx0, dy0, dz0, dw0] = d0;

        // Rank of each axis by offset, 3 is the largest. A comparison is -1 or 0 as an integer, it adds to one rank and subtracts
        // from the other
        I xGreaterEqualY = FS::Masked( dx0 >= dy0, I( -1 ) );
        I xGreaterEqualZ = FS::Masked( dx0 >= dz0, I( -1 ) );
        I xGreaterEqualW = FS::Masked( dx0 >= dw0, I( -1 ) );
        I yGreaterEqualZ = FS::Masked( dy0 >= dz0, I( -1 ) );
        I yGreaterEqualW = FS::Masked( dy0 >= dw0, I( -1 ) );
        I zGreaterEqualW = FS::Masked( dz0 >= dw0, I( -1 ) );

        I rank[4] = {
            I( 0 ) - xGreaterEqualY - xGreaterEqualZ - xGreaterEqualW,
            I( 1 ) + xGreaterEqualY - yGreaterEqualZ - yGreaterEqualW,
            I( 2 ) + xGreaterEqualZ + yGreaterEqualZ - zGreaterEqualW,
            I( 3 ) + xGreaterEqualW + yGreaterEqualW + zGreaterEqualW
        };

        I key = seed ^ xPrimed ^ yPrimed ^ zPrimed ^ wPrimed;
        I step[4] = {
            xPrimed ^ ( xPrimed + I( Primes::X ) ),
            yPrimed ^ ( yPrimed + I( Primes::Y ) ),
            zPrimed ^ ( zPrimed + I( Primes::Z ) ),
            wPrimed ^ ( wPrimed + I( Primes::W ) )
        };

        F falloff0 = Fused::FNMulAdd( dw0, dw0, Fused::FNMulAdd( dz0, dz0, Fused::FNMulAdd( dy0, dy0, Fused::FNMulAdd( dx0, dx0, F( 0.6 ) ) ) ) );
        F falloff4 = falloff0 + Fused::FMulAdd( unskewDelta, F( -4.0 * ( kRoot5 + 3.0 ) / ( kRoot5 + 5.0 ) ), F( -4.0 / 5.0 ) );

        falloff0 = Pow4( FS::Max( falloff0, F( 0 ) ) );
        falloff4 = Pow4( FS::Max( falloff4, F( 0 ) ) );

        sum( key ^ step[0] ^ step[1] ^ step[2] ^ step[3], falloff4,
            dx0 - F( kUnskew * 4 + 1 ), dy0 - F( kUnskew * 4 + 1 ), dz0 - F( kUnskew * 4 + 1 ), dw0 - F( kUnskew * 4 + 1 ) );
        RankedSimplexVertex<3>( sum, key, step, rank, d0, axis );
        RankedSimplexVertex<2>( sum, key, step, rank, d0, axis );
        RankedSimplexVertex<1>( sum, key, step, rank, d0, axis );
        sum( key, falloff0, dx0, dy0, dz0, dw0 );
        return sum.value;
    }
}
