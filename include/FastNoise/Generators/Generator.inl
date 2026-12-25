#include <cassert>
#include <cstring>
#include <tuple>
#include <utility>
#include <vector>

#include "Generator.h"

#pragma warning( disable:4250 )

using namespace FastNoise;

static constexpr size_t kRegisterSize = std::max<size_t>( 4, FS::NativeRegisterCount<float>() * 2 );
using float32v = FS::Register<float, kRegisterSize>;
using int32v = FS::Register<std::int32_t, kRegisterSize>;
using mask32v = typename float32v::MaskType;

// GCC with FMA may evaluate FS::Sin( a ) * freq as poly * ( x * freq ), depending on the code around it. White hashes the bits of its
// positions, its tiles would change. An empty asm because GCC 13 lowers __builtin_assoc_barrier lane by lane on 512 bit vectors
#if defined( __GNUC__ ) && !defined( __clang__ ) && defined( __FMA__ )
#define FASTNOISE_ASSOC_BARRIER( v ) FS::NativeExec<float32v>( []( auto n ) { __asm__( "" : "+v"( n ) ); return n; }, v )
#else
#define FASTNOISE_ASSOC_BARRIER( v ) v
#endif

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Generator, SIMD> : public virtual Generator
{
public:
    // Gen() is dispatched through function pointers to static functions instead of virtual member functions:
    // clang-cl returns float32v through a hidden pointer (always from member functions, and from any function since float32v
    // has user-provided constructors), a plain aggregate returned from a static function stays in registers
#if defined( _MSC_VER ) && !defined( __clang__ )
    // MSVC copies FastSIMD registers returned in zmm registers through the stack in 256 bit halves, use the native types
    struct GenResult
    {
        typename float32v::DoubledType::NativeType v0, v1;

        FS_FORCEINLINE operator float32v() const { return float32v( v0, v1 ); }
    };

    static FS_FORCEINLINE GenResult ToGenResult( const float32v& v )
    {
        return { v.v0.GetNative(), v.v1.GetNative() };
    }

    // Generators inlined into the position array block loop measured slower with MSVC AVX512 (White up to 1.3x)
    static constexpr bool kInlinePlanarBlock = !( SIMD & FastSIMD::FeatureFlag::AVX512_F );
#else
    static constexpr bool kInlinePlanarBlock = true;

    struct GenResult
    {
        typename float32v::DoubledType v0, v1;

        FS_FORCEINLINE operator float32v() const { return float32v( v0, v1 ); }
    };

    static FS_FORCEINLINE GenResult ToGenResult( const float32v& v )
    {
        return { v.v0, v.v1 };
    }
#endif

    // GenAbi<P...> is how a static Gen function takes the seed and the positions P, all two native registers wide, so that they
    // travel in vector registers: Entry<GEN> is the function of a generator, Fn points to it and is called with whole values

    // One argument per value: int32v/float32v themselves, or a GenNative of each
    template<typename SEED, typename... POS>
    struct GenAbiWhole
    {
        using Fn = GenResult( FS_VECTORCALL* )( const DispatchClass*, SEED, POS... );

        template<typename GEN>
        static GenResult FS_VECTORCALL Entry( const DispatchClass* gen, SEED seed, POS... pos )
        {
            return ToGenResult( static_cast<const GEN*>( gen )->GenT( int32v( seed ), float32v( pos )... ) );
        }
    };

    template<typename T>
    using GenHalf = typename T::DoubledType::NativeType;

    template<typename T>
    struct GenNative
    {
        GenHalf<T> v0, v1;

        FS_FORCEINLINE GenNative( const T& v ) : v0( v.v0.GetNative() ), v1( v.v1.GetNative() ) { }
        FS_FORCEINLINE operator T() const { return T( v0, v1 ); }
    };

    // Two arguments per value. The seed is last, in 4D the positions fill the 8 vector argument registers of SysV
    template<typename... P>
    struct GenAbiHalves
    {
        struct Fn
        {
            GenResult( FS_VECTORCALL* entry )( const DispatchClass*, GenHalf<P>..., GenHalf<P>..., GenHalf<int32v>, GenHalf<int32v> );

            FS_FORCEINLINE GenResult operator()( const DispatchClass* gen, int32v seed, P... pos ) const
            {
                return entry( gen, pos.v0.GetNative()..., pos.v1.GetNative()..., seed.v0.GetNative(), seed.v1.GetNative() );
            }
        };

        template<typename GEN>
        static GenResult FS_VECTORCALL Entry( const DispatchClass* gen, GenHalf<P>... pos0, GenHalf<P>... pos1, GenHalf<int32v> seed0, GenHalf<int32v> seed1 )
        {
            return ToGenResult( static_cast<const GEN*>( gen )->GenT( int32v( seed0, seed1 ), P( pos0, pos1 )... ) );
        }
    };

#if FASTSIMD_CURRENT_ARCH_IS( WASM ) || ( FASTSIMD_CURRENT_ARCH_IS( X86 ) && defined( __GNUC__ ) && !defined( __clang__ ) )
    // wasm32 and SysV pass a struct of two registers through memory
    template<typename... P>
    using GenAbi = GenAbiHalves<P...>;
#elif defined( _MSC_VER ) && !defined( __clang__ ) && defined( __AVX512F__ )
    // FastSIMD's 512 bit registers have a copy constructor on MSVC, so it passes a struct of them by reference to a copy
    template<typename... P>
    using GenAbi = GenAbiWhole<GenNative<int32v>, GenNative<P>...>;
#else
    template<typename... P>
    using GenAbi = GenAbiWhole<int32v, P...>;
#endif

    // pos: a float32v per axis
    template<typename... P>
    FS_FORCEINLINE float32v Gen( int32v seed, P... pos ) const
    {
        return std::get<sizeof...( P ) - 2>( mGenFns )( this, seed, pos... );
    }

// Each generator implements a force inlined GenT( seed, x, y[, z[, w]] ). FASTNOISE_REGISTER_NODE rejects a generator without this macro
// Keep FS_VECTORCALL on GenT despite the force inline, removing it changes the code MSVC generates for GenFn (19.51: 17-19 of 135 on AVX2)
#define FASTNOISE_IMPL_GEN_T\
    friend class FastSIMD::DispatchClass<FastNoise::Generator, SIMD>;\
public:\
    static constexpr bool kImplementsGenT = true;\
    DispatchClass() { this->template SetGenFns<DispatchClass>(); }\
private:

    // Number of values in a block, blocks hold up to this many values (a multiple of the vector size). Min/max is accumulated
    // from the stored output once per block, this avoids spilling and reloading the min/max registers around every call
    static constexpr intptr_t kGenBlockSize = int32v::ElementCount * 16;

protected:
    template<typename GEN>
    void SetGenFns()
    {
        std::get<0>( mGenFns ) = { &GenAbi<float32v, float32v>::template Entry<GEN> };
        std::get<1>( mGenFns ) = { &GenAbi<float32v, float32v, float32v>::template Entry<GEN> };
        std::get<2>( mGenFns ) = { &GenAbi<float32v, float32v, float32v, float32v>::template Entry<GEN> };
        mGenBlockFns = &kGenBlockFns<GEN>;
    }

private:
    // The generator's value for its own block functions. wasm32 returns GenResult through memory, so it's evaluated inline there.
    // MSVC AVX512 inlines an Entry that takes GenNative far less often (cellular grids up to 1.14x slower), it gets one with whole values
    template<typename GEN, typename... P>
    static FS_FORCEINLINE GenResult GenFn( const DispatchClass* gen, int32v seed, P... pos )
    {
#if FASTSIMD_CURRENT_ARCH_IS( WASM )
        return ToGenResult( static_cast<const GEN*>( gen )->GenT( seed, pos... ) );
#elif defined( __GNUC__ ) && !defined( __clang__ )
        return typename GenAbi<P...>::Fn{ &GenAbi<P...>::template Entry<GEN> }( gen, seed, pos... );
#else
        return GenAbiWhole<int32v, P...>::template Entry<GEN>( gen, seed, pos... );
#endif
    }

    // Stores the generator's value at the positions to dst, by calling GenFn for its GEN
    template<typename GEN, typename... P>
    static FS_FORCEINLINE void GenStore( const DispatchClass* gen, int32v seed, float* dst, P... pos )
    {
        FS::Store( dst, float32v( GenFn<GEN>( gen, seed, pos... ) ) );
    }

    template<typename GEN, size_t... DIM>
    static void FS_VECTORCALL GenBlockFn( const DispatchClass* gen, int32v seed, const float* __restrict pos, float* __restrict out, intptr_t count )
    {
        for( intptr_t i = 0; i < count; i += int32v::ElementCount )
        {
            GenStore<GEN>( gen, seed, out + i, FS::Load<float32v>( pos + i * sizeof...( DIM ) + DIM * int32v::ElementCount )... );
        }
    }

    // ROW_AXIS of an axis whose positions are in a column table
    static constexpr int kXTable = -1, kZTable = -2;

    // ROW_AXIS: where the positions of each axis are, the index of their vector in rowPos or one of the column tables
    template<typename GEN, int... ROW_AXIS>
    static void FS_VECTORCALL GenGridBlockFn( const DispatchClass* __restrict gen, int32v seed, const float* __restrict xTable, const float* __restrict zTable, const float* __restrict rowPos, intptr_t rows, intptr_t xCount, float* __restrict out )
    {
        for( ; rows > 0; rows--, rowPos += ( ( ROW_AXIS >= 0 ) + ... ) * int32v::ElementCount, out += xCount )
        {
            for( intptr_t i = 0; i < xCount; i += int32v::ElementCount )
            {
                GenStore<GEN>( gen, seed, out + i, FS::Load<float32v>( ROW_AXIS == kXTable ? xTable + i : ROW_AXIS == kZTable ? zTable + i : rowPos + ROW_AXIS * (intptr_t)int32v::ElementCount )... );
            }
        }
    }

    template<typename GEN, size_t... DIM>
    static void FS_VECTORCALL GenBlockPlanarFn( const DispatchClass* gen, int32v seed, const float* const* axes, const float* offsets, float* out, intptr_t begin, intptr_t end )
    {
        for( intptr_t i = begin; i < end; i += int32v::ElementCount )
        {
            float32v pos[] = { ( float32v( offsets[DIM] ) + FS::Load<float32v>( axes[DIM] + i ) )... };
            if constexpr( kInlinePlanarBlock )
            {
                GenStore<GEN>( gen, seed, out + i, pos[DIM]... );
            }
            else
            {
                FS::Store( out + i, gen->Gen( seed, pos[DIM]... ) );
            }
        }
    }

    template<typename... P>
    using GenFnPtr = typename GenAbi<P...>::Fn;

    std::tuple<GenFnPtr<float32v, float32v>, GenFnPtr<float32v, float32v, float32v>, GenFnPtr<float32v, float32v, float32v, float32v>> mGenFns; // 2D, 3D, 4D

    // The block functions only run once per block, a table per generator class instead of 10 pointers in every node
    struct GenBlockFns
    {
        // Evaluates count values from positions stored per vector as { x[N], y[N], ... } (N = float32v::ElementCount)
        void( FS_VECTORCALL* block[3] )( const DispatchClass*, int32v, const float* __restrict, float* __restrict, intptr_t );
        // Evaluates rows of xCount values (a multiple of N) on a uniform grid: x from the column table xTable, the other
        // positions are constant per row and stored as DIMS - 1 vectors per row in rowPos. rowPos and out are restrict, so an
        // inlined generator's work on the row positions alone moves out of the row loop (the y hash for White, sin( y ) for SineWave)
        // The last one is for GenTileable2D: its 4D positions x and z are column tables, only y and w are constant per row
        void( FS_VECTORCALL* gridRows[4] )( const DispatchClass* __restrict, int32v, const float* __restrict, const float* __restrict, const float* __restrict, intptr_t, intptr_t, float* __restrict );
        // Evaluates out[begin, end) from positions stored per axis, { offsets[0] + axes[0][i], offsets[1] + axes[1][i], ... }.
        // The positions are loaded in axis order (braced init): fast-math reassociation in an inlined generator depends on that
        // order, loaded right to left (MS ABI argument order) DomainRotatePlane's output changed
        void( FS_VECTORCALL* planar[3] )( const DispatchClass*, int32v, const float* const*, const float*, float*, intptr_t, intptr_t );
    };

    template<typename GEN>
    static constexpr GenBlockFns kGenBlockFns =
    {
        { &GenBlockFn<GEN, 0, 1>, &GenBlockFn<GEN, 0, 1, 2>, &GenBlockFn<GEN, 0, 1, 2, 3> },
        { &GenGridBlockFn<GEN, kXTable, 0>, &GenGridBlockFn<GEN, kXTable, 0, 1>, &GenGridBlockFn<GEN, kXTable, 0, 1, 2>, &GenGridBlockFn<GEN, kXTable, 0, kZTable, 1> },
        { &GenBlockPlanarFn<GEN, 0, 1>, &GenBlockPlanarFn<GEN, 0, 1, 2>, &GenBlockPlanarFn<GEN, 0, 1, 2, 3> },
    };

    const GenBlockFns* mGenBlockFns;

public:
    FastSIMD::FeatureSet GetActiveFeatureSet() const final
    {
        return FastSIMD::FeatureSetDefault();
    }

    using VoidPtrStorageType = const DispatchClass<Generator, SIMD>*;

    void SetSourceSIMDPtr( const Generator* base, const void** simdPtr ) final
    {
        if( !base )
        {
            *simdPtr = nullptr;
            return;
        }
        auto simd = dynamic_cast<VoidPtrStorageType>( base );

        assert( simd );
        *simdPtr = reinterpret_cast<const void*>( simd );
    }

    template<typename T, typename... POS>
    static FS_FORCEINLINE float32v FS_VECTORCALL GetSourceValue( const FastNoise::HybridSourceT<T>& memberVariable, int32v seed, POS... pos )
    {
        if( memberVariable.simdGeneratorPtr )
        {
            auto simdGen = reinterpret_cast<VoidPtrStorageType>( memberVariable.simdGeneratorPtr );

            return simdGen->Gen( seed, pos... );
        }
        return float32v( memberVariable.constant );
    }

    template<typename T, typename... POS>
    static FS_FORCEINLINE float32v FS_VECTORCALL GetSourceValue( const FastNoise::GeneratorSourceT<T>& memberVariable, int32v seed, POS... pos )
    {
        assert( memberVariable.simdGeneratorPtr );
        auto simdGen = reinterpret_cast<VoidPtrStorageType>( memberVariable.simdGeneratorPtr );

        return simdGen->Gen( seed, pos... );
    }

    // Returns op( source, inputs... ) with the values at pos, for sources = std::tie( source, inputs... )
    // An input is a possible call that the positions and the values so far have to be kept across, also when it turns out to be a
    // constant. So there is a path for when all inputs are constant, with only the source call. It passes the inputs to op as float
    template<typename... T, typename OP, typename... POS>
    static FS_FORCEINLINE float32v CombineSourceValues( const std::tuple<T...>& sources, OP op, int32v seed, POS... pos )
    {
        return CombineSourceValues( std::make_index_sequence<sizeof...( T ) - 1>(), sources, op, seed, pos... );
    }

    template<size_t... I, typename... T, typename OP, typename... POS>
    static FS_FORCEINLINE float32v CombineSourceValues( std::index_sequence<I...>, const std::tuple<T...>& sources, OP op, int32v seed, POS... pos )
    {
        // With && instead of & clang moves this path out of line (Remap up to 1.25x slower)
        if( ( ( std::get<I + 1>( sources ).simdGeneratorPtr == nullptr ) & ... ) )
        {
            // Read before the source call, otherwise clang merges the source calls of both paths
            float constants[] = { std::get<I + 1>( sources ).constant... };

            return op( GetSourceValue( std::get<0>( sources ), seed, pos... ), constants[I]... );
        }

        float32v source = GetSourceValue( std::get<0>( sources ), seed, pos... );
        float32v inputs[] = { GetSourceValue( std::get<I + 1>( sources ), seed, pos... )... };

        return op( source, inputs[I]... );
    }

    template<typename T>
    static FS_FORCEINLINE const DispatchClass<T, SIMD>* GetSourceSIMD( const FastNoise::GeneratorSourceT<T>& memberVariable )
    {
        assert( memberVariable.simdGeneratorPtr );
        auto simdGen = reinterpret_cast<VoidPtrStorageType>( memberVariable.simdGeneratorPtr );

        auto simdT = static_cast<const FastSIMD::DispatchClass<T, SIMD>*>( simdGen );
        return simdT;
    }

    // Called once by every public Gen function, returns the seed for its Gen calls: all bits of the noise depend on all bits of the seed
    // (murmur3 fmix32). The hashes of the noises don't mix it that well, there a seed bit only affects the bits above it
    static int BeginGen( int seed )
    {
        GenCallCount()++;

        uint32_t hash = (uint32_t)seed;
        hash ^= hash >> 16;
        hash *= 0x85EBCA6Bu;
        hash ^= hash >> 13;
        hash *= 0xC2B2AE35u;
        hash ^= hash >> 16;
        return (int)hash;
    }

    // Tells GeneratorCache which values are from the current public Gen call: between calls the sources can change, and a freed source's
    // address can be used again
    static FS_FORCEINLINE std::uint32_t& GenCallCount()
    {
        thread_local static std::uint32_t Count = 0;
        return Count;
    }

    FastNoise::OutputMinMax GenUniformGrid2D( float* noiseOut, float xOffset, float yOffset, int xCount, int yCount, float xStepSize, float yStepSize, int seed ) const final
    {
        return GenUniformGrid<0, 1>( noiseOut, { xCount, yCount }, { xOffset, yOffset }, { xStepSize, yStepSize }, seed );
    }

    FastNoise::OutputMinMax GenUniformGrid3D( float* noiseOut, float xOffset, float yOffset, float zOffset, int xCount, int yCount, int zCount, float xStepSize, float yStepSize, float zStepSize, int seed ) const final
    {
        return GenUniformGrid<0, 1, 2>( noiseOut, { xCount, yCount, zCount }, { xOffset, yOffset, zOffset }, { xStepSize, yStepSize, zStepSize }, seed );
    }

    FastNoise::OutputMinMax GenUniformGrid4D( float* noiseOut, float xOffset, float yOffset, float zOffset, float wOffset, int xCount, int yCount, int zCount, int wCount, float xStepSize, float yStepSize, float zStepSize, float wStepSize, int seed ) const final
    {
        return GenUniformGrid<0, 1, 2, 3>( noiseOut, { xCount, yCount, zCount, wCount }, { xOffset, yOffset, zOffset, wOffset }, { xStepSize, yStepSize, zStepSize, wStepSize }, seed );
    }

    FastNoise::OutputMinMax GenPositionArray2D( float* noiseOut, int count, const float* xPosArray, const float* yPosArray, float xOffset, float yOffset, int seed ) const final
    {
        return GenPositionArray<0, 1>( noiseOut, count, { xPosArray, yPosArray }, { xOffset, yOffset }, seed );
    }

    FastNoise::OutputMinMax GenPositionArray3D( float* noiseOut, int count, const float* xPosArray, const float* yPosArray, const float* zPosArray, float xOffset, float yOffset, float zOffset, int seed ) const final
    {
        return GenPositionArray<0, 1, 2>( noiseOut, count, { xPosArray, yPosArray, zPosArray }, { xOffset, yOffset, zOffset }, seed );
    }

    FastNoise::OutputMinMax GenPositionArray4D( float* noiseOut, int count, const float* xPosArray, const float* yPosArray, const float* zPosArray, const float* wPosArray, float xOffset, float yOffset, float zOffset, float wOffset, int seed ) const final
    {
        return GenPositionArray<0, 1, 2, 3>( noiseOut, count, { xPosArray, yPosArray, zPosArray, wPosArray }, { xOffset, yOffset, zOffset, wOffset }, seed );
    }

    float GenSingle2D( float x, float y, int seed ) const final
    {
        return FS::Extract0( Gen( int32v( BeginGen( seed ) ), float32v( x ), float32v( y ) ) );
    }

    float GenSingle3D( float x, float y, float z, int seed ) const final
    {
        return FS::Extract0( Gen( int32v( BeginGen( seed ) ), float32v( x ), float32v( y ), float32v( z ) ) );
    }

    float GenSingle4D( float x, float y, float z, float w, int seed ) const final
    {
        return FS::Extract0( Gen( int32v( BeginGen( seed ) ), float32v( x ), float32v( y ), float32v( z ), float32v( w ) ) );
    }

    FastNoise::OutputMinMax GenTileable2D( float* noiseOut, int xSize, int ySize, float xStepSize, float yStepSize, int seed ) const final
    {
        float pi2Recip( 0.15915493667f );
        float xSizePi = (float)xSize * pi2Recip;
        float ySizePi = (float)ySize * pi2Recip;
        float32v xFreq = float32v( xSizePi * xStepSize );
        float32v yFreq = float32v( ySizePi * yStepSize );
        float32v xMul = float32v( 1 / xSizePi );
        float32v yMul = float32v( 1 / ySizePi );

        // Not at the top of the function: before the constants above it changes how clang groups their fast-math products
        if( xSize <= 0 || ySize <= 0 )
        {
            return {};
        }
        seed = BeginGen( seed );

        int32v xSizeV( xSize );
        int32v xMax = xSizeV + int32v( -1 );

        // xPos/zPos are the same in every row, compute them once per column. The tables continue past the
        // end of the row with its first columns, so the vector starting at any column is a contiguous load
        intptr_t xTableSize = xSize + (intptr_t)int32v::ElementCount;

        // On the stack unless the rows are long, a heap allocation costs about as much as a small tile
        alignas( 64 ) float xTablesStack[( kTileableStackMaxXSize + 2 * int32v::ElementCount ) * 2];
        std::vector<float> xTablesHeap;
        float* xPosTable = xTablesStack;

        if( xSize > kTileableStackMaxXSize )
        {
            xTablesHeap.resize( ( xTableSize + int32v::ElementCount ) * 2 );
            xPosTable = xTablesHeap.data();
        }
        float* zPosTable = xPosTable + xTableSize + int32v::ElementCount;

        for( intptr_t column = 0; column < xTableSize; column += int32v::ElementCount )
        {
            int32v columnIdx = int32v( (int32_t)column ) + FS::LoadIncremented<int32v>();

            for( mask32v wrap; FS::AnyMask( wrap = columnIdx > xMax ); )
            {
                columnIdx = FS::MaskedSub( wrap, columnIdx, xSizeV );
            }

            float32v xPos, zPos;
            TileablePos( columnIdx, xMul, xFreq, xPos, zPos );

            FS::Store( &xPosTable[column], xPos );
            FS::Store( &zPosTable[column], zPos );
        }

        // Rows of whole vectors: y and w are the same for every value of a row
        if( xSize % (int)int32v::ElementCount == 0 )
        {
            return GenRows<2>( noiseOut, xSize, ySize,
                [&]( intptr_t row, float* rowPos )
                {
                    float32v yPos, wPos;
                    TileablePos( int32v( (int32_t)row ), yMul, yFreq, yPos, wPos );
                    StoreBlockPositions( rowPos, yPos, wPos );
                },
                [&]( const float* rowPos, intptr_t rows, float* out )
                {
                    mGenBlockFns->gridRows[3]( this, int32v( seed ), xPosTable, zPosTable, rowPos, rows, xSize, out );
                } );
        }

        int32v xIdx = FS::LoadIncremented<int32v>();
        int32v yIdx( 0 );

        AxisReset<true>( xIdx, yIdx, xMax, xSizeV, xSize );

        intptr_t xNextWrap = xSize;
        intptr_t xColumn = 0;

        float32v yPos, wPos;
        TileablePos( yIdx, yMul, yFreq, yPos, wPos );

        return GenBuffered<0, 1, 2, 3>( noiseOut, (intptr_t)xSize * ySize, seed,
            [&]( float* blockPos )
            {
                StoreBlockPositions( blockPos, FS::Load<float32v>( &xPosTable[xColumn] ), yPos, FS::Load<float32v>( &zPosTable[xColumn] ), wPos );
            },
            [&]( intptr_t index )
            {
                xIdx += int32v( int32v::ElementCount );

                for( xColumn += int32v::ElementCount; xColumn >= xSize; xColumn -= xSize ) {}

                if( AxisResetIfWrapped( xIdx, yIdx, xMax, xSizeV, xSize, index, xNextWrap ) )
                {
                    TileablePos( yIdx, yMul, yFreq, yPos, wPos );
                }
            } );
    }

private:
    // Longest row for the uniform grid row path, its x table is on the stack
    static constexpr intptr_t kGridRowsMaxXCount = 2048;

    // Longest row with GenTileable2D's x/z tables on the stack
    static constexpr intptr_t kTileableStackMaxXSize = 512;

    // Position on a uniform grid axis. White hashes the bits of its positions, they have to round the same way on every axis
    static FS_FORCEINLINE float32v GridPos( int32v idx, float32v stepSize, float32v offset )
    {
#if defined( __clang__ ) && defined( __aarch64__ ) && FASTSIMD_IS_RELAXED
        // It depends on the code around it if clang fuses FS::FMulAdd on AArch64
        return FS::NativeExec<float32v>( []( auto i, auto step, auto o ) { return vfmaq_f32( o, i, step ); }, FS::Convert<float>( idx ), stepSize, offset );
#else
        return FS::FMulAdd( FS::Convert<float>( idx ), stepSize, offset );
#endif
    }

    // The pair of tileable positions of an axis, on a circle: ( cos( a ), sin( a ) ) * freq
    static FS_FORCEINLINE void TileablePos( int32v idx, float32v mul, float32v freq, float32v& cosPos, float32v& sinPos )
    {
        float32v a = FS::Convert<float>( idx ) * mul;

        cosPos = FS::Cos( a ) * freq;
        sinPos = FASTNOISE_ASSOC_BARRIER( FS::Sin( a ) ) * freq;
    }

    // Rows of whole vectors, or rows shorter than a vector that pack exactly into whole vectors: xCount divides N and
    // yCount is a multiple of N / xCount, so the rows in a vector differ only in y (e.g. 16 wide chunks on AVX512)
    template<size_t DIMS>
    static FS_FORCEINLINE bool IsGridRowsSize( const int ( &count )[DIMS] )
    {
        if( count[0] > kGridRowsMaxXCount )
        {
            return false;
        }
        if( count[0] % (int)int32v::ElementCount == 0 )
        {
            return true;
        }
        return (int)int32v::ElementCount % count[0] == 0 && count[1] % ( (int)int32v::ElementCount / count[0] ) == 0;
    }

    template<size_t... DIM>
    FastNoise::OutputMinMax GenUniformGrid( float* noiseOut, const int ( &count )[sizeof...( DIM )], const float ( &offset )[sizeof...( DIM )], const float ( &stepSize )[sizeof...( DIM )], int seed ) const
    {
        constexpr size_t DIMS = sizeof...( DIM );

        if( ( ( count[DIM] <= 0 ) || ... ) )
        {
            return {};
        }
        seed = BeginGen( seed );
        if( IsGridRowsSize( count ) )
        {
            return GenUniformGridRows( noiseOut, count, offset, stepSize, seed );
        }

        int32v idx[DIMS];
        int32v size[DIMS - 1];
        int32v maxIdx[DIMS - 1];
        intptr_t stride[DIMS - 1];
        intptr_t nextWrap[DIMS - 1];

        for( size_t dim = 0; dim < DIMS; dim++ )
        {
            idx[dim] = int32v( 0 );
        }
        idx[0] += FS::LoadIncremented<int32v>();

        intptr_t totalValues = 1;

        for( size_t dim = 0; dim + 1 < DIMS; dim++ )
        {
            totalValues *= count[dim];
            size[dim] = int32v( count[dim] );
            maxIdx[dim] = size[dim] + int32v( -1 );
            stride[dim] = nextWrap[dim] = totalValues;

            AxisReset<true>( idx[dim], idx[dim + 1], maxIdx[dim], size[dim], totalValues );
        }
        totalValues *= count[DIMS - 1];

        // The positions of the axes above x only change when a lane wraps onto the next row, plane or volume
        float32v pos[DIMS];

        for( size_t dim = 1; dim < DIMS; dim++ )
        {
            pos[dim] = GridPos( idx[dim], float32v( stepSize[dim] ), float32v( offset[dim] ) );
        }

        float32v xScale( stepSize[0] );
        float32v xOffset( offset[0] );

        return GenBuffered<DIM...>( noiseOut, totalValues, seed,
            [&]( float* blockPos )
            {
                pos[0] = GridPos( idx[0], xScale, xOffset );

                StoreBlockPositions( blockPos, pos[DIM]... );
            },
            [&]( intptr_t index )
            {
                idx[0] += int32v( int32v::ElementCount );

                // Every multiple of an axis stride is a multiple of the stride below it, so a wrap always follows a wrap below
                size_t wrapped = 0;

                // x wraps in (nearly) every iteration for typical 4D sizes, a branch on it would mispredict
                if constexpr( DIMS == 4 )
                {
                    AxisReset<false>( idx[0], idx[1], maxIdx[0], size[0], stride[0] );
                    pos[1] = GridPos( idx[1], float32v( stepSize[1] ), float32v( offset[1] ) );
                    wrapped = 1;
                }

                while( wrapped + 1 < DIMS && AxisResetIfWrapped( idx[wrapped], idx[wrapped + 1], maxIdx[wrapped], size[wrapped], stride[wrapped], index, nextWrap[wrapped] ) )
                {
                    wrapped++;
                }

                for( size_t dim = 1; dim <= wrapped; dim++ )
                {
                    pos[dim] = GridPos( idx[dim], float32v( stepSize[dim] ), float32v( offset[dim] ) );
                }
            } );
    }

    // Uniform grid with rows of whole vectors: x is the same in every row and comes from a column table, the other
    // positions are constant per row, so no positions are stored per vector. Every position is the same vector
    // FMulAdd of the same index as in the per vector loop, the output is identical.
    // Rows shorter than a vector are packed N / xCount per vector: the x table repeats the row, y is per lane
    // (first y + the lane's row in the vector) and z/w are the same for the whole vector
    template<size_t DIMS>
    FastNoise::OutputMinMax GenUniformGridRows( float* noiseOut, const int ( &count )[DIMS], const float ( &offset )[DIMS], const float ( &stepSize )[DIMS], int seed ) const
    {
        intptr_t xCount = count[0];
        intptr_t rowsPerVector = xCount < (intptr_t)int32v::ElementCount ? (intptr_t)int32v::ElementCount / xCount : 1;
        intptr_t rowLength = xCount * rowsPerVector;
        intptr_t totalRows = 1;

        for( size_t dim = 1; dim < DIMS; dim++ )
        {
            totalRows *= count[dim];
        }
        totalRows /= rowsPerVector;

        // Column and row of each lane: lane and 0 unless the rows are shorter than a vector
        alignas( 64 ) int32_t laneColumnArray[int32v::ElementCount];
        alignas( 64 ) int32_t laneRowArray[int32v::ElementCount];

        for( intptr_t lane = 0; lane < (intptr_t)int32v::ElementCount; lane++ )
        {
            laneColumnArray[lane] = (int32_t)( lane % xCount );
            laneRowArray[lane] = (int32_t)( lane / xCount );
        }
        int32v laneColumn = FS::Load<int32v>( laneColumnArray );
        int32v laneRow = FS::Load<int32v>( laneRowArray );

        alignas( 64 ) float xTable[kGridRowsMaxXCount];

        for( intptr_t column = 0; column < rowLength; column += int32v::ElementCount )
        {
            FS::Store( &xTable[column], GridPos( int32v( (int32_t)column ) + laneColumn, float32v( stepSize[0] ), float32v( offset[0] ) ) );
        }

        int32_t rowIdx[DIMS] = {}; // By axis, rowIdx[0] is not used

        return GenRows<DIMS - 1>( noiseOut, rowLength, totalRows,
            [&]( intptr_t, float* rowPos )
            {
                FS::Store( rowPos, GridPos( int32v( rowIdx[1] ) + laneRow, float32v( stepSize[1] ), float32v( offset[1] ) ) );

                for( size_t dim = 2; dim < DIMS; dim++ )
                {
                    FS::Store( &rowPos[( dim - 1 ) * int32v::ElementCount], GridPos( int32v( rowIdx[dim] ), float32v( stepSize[dim] ), float32v( offset[dim] ) ) );
                }

                // Next row: y += rowsPerVector (yCount is a multiple of it), carrying into z and w
                rowIdx[1] += (int32_t)rowsPerVector;

                for( size_t dim = 1; dim + 1 < DIMS && rowIdx[dim] == count[dim]; dim++ )
                {
                    rowIdx[dim] = 0;
                    rowIdx[dim + 1]++;
                }
            },
            [&]( const float* rowPos, intptr_t rows, float* out )
            {
                mGenBlockFns->gridRows[DIMS - 2]( this, int32v( seed ), xTable, nullptr, rowPos, rows, rowLength, out );
            } );
    }

    // Evaluates totalRows rows of rowLength values a block of rows at a time: fillRow( row, rowPos ) stores the ROW_AXES
    // positions that are constant per row, runRows( rowPos, rows, out ) evaluates a block
    template<size_t ROW_AXES, typename FILL_ROW, typename RUN_ROWS>
    FS_FORCEINLINE FastNoise::OutputMinMax GenRows( float* noiseOut, intptr_t rowLength, intptr_t totalRows, FILL_ROW fillRow, RUN_ROWS runRows ) const
    {
        float32v min( kInfinity );
        float32v max( -kInfinity );

        // Whole rows per block, at least one
        constexpr intptr_t kMaxBlockRows = kGenBlockSize / (intptr_t)int32v::ElementCount;
        intptr_t blockRows = std::max<intptr_t>( 1, kGenBlockSize / rowLength );

        alignas( 64 ) float rowPos[kMaxBlockRows * ROW_AXES * int32v::ElementCount];

        for( intptr_t row = 0; row < totalRows; )
        {
            intptr_t rows = std::min<intptr_t>( blockRows, totalRows - row );

            for( intptr_t blockRow = 0; blockRow < rows; blockRow++ )
            {
                fillRow( row + blockRow, &rowPos[blockRow * ROW_AXES * int32v::ElementCount] );
            }

            intptr_t blockIndex = row * rowLength;
            row += rows;

            runRows( rowPos, rows, &noiseOut[blockIndex] );
            AccumulateMinMax( noiseOut, blockIndex, row * rowLength, min, max );
        }

        return ReduceMinMax( min, max );
    }

    // Evaluates totalValues values from positions computed one vector at a time: storePos( blockPos ) stores the current
    // vector's positions, advance( index ) moves on to the vector starting at value index. The positions are buffered per
    // block and evaluated with one block function call: the loop computing them keeps its state in registers instead of
    // spilling it around every Gen call, and small generators inline into the block loop
    template<size_t... DIM, typename STORE_POS, typename ADVANCE>
    FS_FORCEINLINE FastNoise::OutputMinMax GenBuffered( float* noiseOut, intptr_t totalValues, int seed, STORE_POS storePos, ADVANCE advance ) const
    {
        float32v min( kInfinity );
        float32v max( -kInfinity );

        intptr_t index = 0;

        alignas( 64 ) float posBuffer[kGenBlockSize * sizeof...( DIM )];

        while( index < totalValues - (intptr_t)int32v::ElementCount )
        {
            intptr_t blockIndex = index;
            intptr_t blockEnd = std::min<intptr_t>( index + kGenBlockSize, totalValues - (intptr_t)int32v::ElementCount );

            float* blockPos = posBuffer;

            do
            {
                storePos( blockPos );

                blockPos += sizeof...( DIM ) * int32v::ElementCount;
                index += int32v::ElementCount;

                advance( index );
            }
            while( index < blockEnd );

            mGenBlockFns->block[sizeof...( DIM ) - 2]( this, int32v( seed ), posBuffer, &noiseOut[blockIndex], index - blockIndex );
            AccumulateMinMax( noiseOut, blockIndex, index, min, max );
        }

        // The last vector can run past the output, StoreRemaining only stores its values
        storePos( posBuffer );

        float32v gen = Gen( int32v( seed ), FS::Load<float32v>( &posBuffer[DIM * int32v::ElementCount] )... );

        return StoreRemaining( noiseOut, totalValues, index, min, max, gen );
    }

    // Position arrays are read in place, block by block (copying their positions measured slower on AVX512)
    template<size_t... DIM>
    FastNoise::OutputMinMax GenPositionArray( float* noiseOut, intptr_t count, const float* const ( &axes )[sizeof...( DIM )], const float ( &offsets )[sizeof...( DIM )], int seed ) const
    {
        if( count <= 0 )
        {
            return {};
        }
        seed = BeginGen( seed );

        float32v min( kInfinity );
        float32v max( -kInfinity );

        // Whole vectors before the last one, which can overlap the one before it
        const intptr_t blocksEnd = ( count - 1 ) / (intptr_t)int32v::ElementCount * (intptr_t)int32v::ElementCount;
        intptr_t index = 0;

        while( index < blocksEnd )
        {
            intptr_t blockEnd = std::min<intptr_t>( index + kGenBlockSize, blocksEnd );

            mGenBlockFns->planar[sizeof...( DIM ) - 2]( this, int32v( seed ), axes, offsets, noiseOut, index, blockEnd );
            AccumulateMinMax( noiseOut, index, blockEnd, min, max );

            index = blockEnd;
        }

        float32v gen = Gen( int32v( seed ), ( float32v( offsets[DIM] ) + LoadRemaining( axes[DIM], count, index ) )... );

        return StoreRemaining<true>( noiseOut, count, index, min, max, gen );
    }

    template<bool INITIAL>
    static FS_FORCEINLINE void AxisReset( int32v& aIdx, int32v& bIdx, int32v aMax, int32v aSize, size_t aStep )
    {
        for( size_t resetLoop = INITIAL ? aStep : 0; resetLoop < int32v::ElementCount; resetLoop += aStep )
        {
            mask32v aReset = aIdx > aMax;
            bIdx = FS::MaskedIncrement( aReset, bIdx );
            aIdx = FS::MaskedSub( aReset, aIdx, aSize );
        }
    }

    // The reset is a no-op unless a lane crossed a multiple of aStep this iteration (lanes cover [index, index + ElementCount)),
    // nextWrap is the first multiple of aStep after the previous iteration's first lane. Returns true if the reset ran
    static FS_FORCEINLINE bool AxisResetIfWrapped( int32v& aIdx, int32v& bIdx, int32v aMax, int32v aSize, intptr_t aStep, intptr_t index, intptr_t& nextWrap )
    {
        if( index + (intptr_t)int32v::ElementCount > nextWrap )
        {
            AxisReset<false>( aIdx, bIdx, aMax, aSize, aStep );

            while( nextWrap <= index )
            {
                nextWrap += aStep;
            }
            return true;
        }
        return false;
    }

    // Stores one vector per position, one after the other
    template<typename... P>
    static FS_FORCEINLINE void StoreBlockPositions( float* blockPos, P... pos )
    {
        ( ( FS::Store( blockPos, pos ), blockPos += int32v::ElementCount ), ... );
    }

    static FS_FORCEINLINE void AccumulateMinMax( const float* noiseOut, intptr_t index, intptr_t endIndex, float32v& min, float32v& max )
    {
#if FASTNOISE_CALC_MIN_MAX
        for( ; index < endIndex; index += int32v::ElementCount )
        {
            float32v stored = FS::Load<float32v>( &noiseOut[index] );
            min = FS::Min( min, stored );
            max = FS::Max( max, stored );
        }
#endif
    }

    static FS_FORCEINLINE float32v LoadRemaining( const float* loadPtr, intptr_t totalValues, intptr_t index )
    {
        if( index == 0 )
        {
            intptr_t remaining = totalValues - index;

            float32v load;
            std::memcpy( &load, loadPtr, remaining * sizeof( float ) );
            return load;
        }

        return FS::Load<float32v>( &loadPtr[totalValues - float32v::ElementCount] );
    }

    static FS_FORCEINLINE FastNoise::OutputMinMax ReduceMinMax( float32v min, float32v max )
    {
        FastNoise::OutputMinMax minMax;
#if FASTNOISE_CALC_MIN_MAX
        float* minP = reinterpret_cast<float*>(&min);
        float* maxP = reinterpret_cast<float*>(&max);
        for( size_t i = 0; i < int32v::ElementCount; i++ )
        {
            minMax << FastNoise::OutputMinMax{ minP[i], maxP[i] };
        }
#endif
        return minMax;
    }

    template<bool LOADREMAINING = false>
    static FS_FORCEINLINE FastNoise::OutputMinMax StoreRemaining( float* noiseOut, intptr_t totalValues, intptr_t index, float32v min, float32v max, float32v finalGen )
    {
        FastNoise::OutputMinMax minMax;
        intptr_t remaining = totalValues - index;

        if( LOADREMAINING ? index == 0 : remaining != (intptr_t)int32v::ElementCount )
        {
            std::memcpy( &noiseOut[index], &finalGen, remaining * sizeof( float ) );

#if FASTNOISE_CALC_MIN_MAX
            do
            {
                minMax << noiseOut[index];
            }
            while( ++index < totalValues );
#endif
        }
        else
        {
            FS::Store( &noiseOut[totalValues - float32v::ElementCount], finalGen );

#if FASTNOISE_CALC_MIN_MAX
            min = FS::Min( min, finalGen );
            max = FS::Max( max, finalGen );
#endif
        }

        return minMax << ReduceMinMax( min, max );
    }

    int32_t ReferencesFetchAdd( int32_t add ) const noexcept final
    {
        if( add )
        {
            return mReferences.fetch_add( add, std::memory_order_relaxed );
        }

        return mReferences.load( std::memory_order_relaxed );
    }
    
    mutable std::atomic<uint32_t> mReferences = 0;
};
