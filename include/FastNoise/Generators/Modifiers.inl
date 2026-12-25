#include "Modifiers.h"

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<DomainScale, SIMD> final : public virtual DomainScale, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;
    
    template<typename... P> 
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        return this->GetSourceValue( mSource, seed, (pos * float32v( mScale ))... );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<DomainOffset, SIMD> final : public virtual DomainOffset, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;
    
    template<typename... P> 
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        return GenT( std::index_sequence_for<P...>(), seed, pos... );
    }

    template<size_t... I, typename... P>
    FS_FORCEINLINE float32v GenT( std::index_sequence<I...>, int32v seed, P... pos ) const
    {
        // Constant offsets have their own path, see CombineSourceValues
        if( ( !mOffset[I].simdGeneratorPtr && ... ) )
        {
            return this->GetSourceValue( mSource, seed, ( pos + float32v( mOffset[I].constant ) )... );
        }

        // Braced init evaluates left to right; expanding into the call is right to left on the MS ABI, which changes fast-math output
        float32v offsetPos[] = { ( pos + this->GetSourceValue( mOffset[I], seed, pos... ) )... };

        return this->GetSourceValue( mSource, seed, offsetPos[I]... );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<DomainRotate, SIMD> final : public virtual DomainRotate, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    FS_FORCEINLINE float32v FS_VECTORCALL GenT( int32v seed, float32v x, float32v y ) const
    {
        if( mPitchSin == 0.0f && mRollSin == 0.0f )
        {
            return this->GetSourceValue( mSource, seed,
                FS::FNMulAdd( y, float32v( mYawSin ), x * float32v( mYawCos ) ),
                FS::FMulAdd( x, float32v( mYawSin ), y * float32v( mYawCos ) ) );
        }

        return GenT( seed, x, y, float32v( 0 ) );
    }

    FS_FORCEINLINE float32v FS_VECTORCALL GenT( int32v seed, float32v x, float32v y, float32v z ) const
    {
        return this->GetSourceValue( mSource, seed,
            FS::FMulAdd( x, float32v( mXa ), FS::FMulAdd( y, float32v( mXb ), z * float32v( mXc ) ) ),
            FS::FMulAdd( x, float32v( mYa ), FS::FMulAdd( y, float32v( mYb ), z * float32v( mYc ) ) ),
            FS::FMulAdd( x, float32v( mZa ), FS::FMulAdd( y, float32v( mZb ), z * float32v( mZc ) ) ) );
    }

    FS_FORCEINLINE float32v FS_VECTORCALL GenT( int32v seed, float32v x, float32v y, float32v z, float32v w ) const
    {
        // No rotation for 4D yet
        return this->GetSourceValue( mSource, seed, x, y, z, w );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<SeedOffset, SIMD> final : public virtual SeedOffset, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        return this->GetSourceValue( mSource, seed + int32v( mOffset ), pos... );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Remap, SIMD> final : public virtual Remap, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        auto op = [this]( float32v source, float32v fromMin, float32v fromMax, float32v toMin, float32v toMax )
        {
            float32v result = toMin + ( ( source - fromMin ) / ( fromMax - fromMin ) * ( toMax - toMin ) );

            if( mClampOutput == Boolean::True )
            {
                result = FS::Max( result, toMin );
                result = FS::Min( result, toMax );
            }

            return result;
        };

        return this->CombineSourceValues( std::tie( mSource, mFromMin, mFromMax, mToMin, mToMax ), op, seed, pos... );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<ConvertRGBA8, SIMD> final : public virtual ConvertRGBA8, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        float32v source = this->GetSourceValue( mSource, seed, pos... );
        
        source = FS::Min( source, float32v( mMax ));
        source = FS::Max( source, float32v( mMin ));
        source -= float32v( mMin );

        source *= float32v( 255.0f / (mMax - mMin) );

        int32v byteVal = FS::Convert<std::int32_t>( source );

        int32v output = int32v( 255 << 24 );
        output |= byteVal;
        output |= byteVal << 8;
        output |= byteVal << 16;

        return FS::Cast<float>( output );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Terrace, SIMD> final : public virtual Terrace, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        auto op = [this]( float32v source, auto smoothness )
        {
            source *= float32v( mStepCount );
            float32v rounded = FS::Round( source );

            if constexpr( std::is_same_v<decltype( smoothness ), float> )
            {
                if( smoothness != 0.0f )
                {
                    rounded = Smooth( source, rounded, float32v( mSmoothnessRecip ) );
                }
            }
            else
            {
                mask32v smoothnessMask = smoothness != float32v( 0.0f );

                if( FS::AnyMask( smoothnessMask ) )
                {
                    rounded = FS::Select( smoothnessMask, Smooth( source, rounded, float32v( 1.0f ) + FS::Reciprocal( smoothness ) ), rounded );
                }
            }

            return rounded * float32v( mStepCountRecip );
        };

        return this->CombineSourceValues( std::tie( mSource, mSmoothness ), op, seed, pos... );
    }

    static FS_FORCEINLINE float32v Smooth( float32v source, float32v rounded, float32v smoothnessRecip )
    {
        float32v diff = rounded - source;
        mask32v diffSign = diff < float32v( 0 );

        diff = FS::Abs( diff );
        diff = float32v( 0.5f ) - diff;

        diff *= smoothnessRecip;
        diff = FS::Min( diff, float32v( 0.5f ) );
        diff = FS::Select( diffSign, float32v( 0.5f ) - diff, diff - float32v( 0.5f ) );

        return rounded + diff;
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<PingPong, SIMD> final : public virtual PingPong, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    static float32v PingPong( float32v t )
    {
        t -= FS::Floor( t * float32v( 0.5f ) ) * float32v( 2 );
        return FS::Select( t < float32v( 1 ), t, float32v( 2 ) - t );
    }

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        float32v pingPongStrength = this->GetSourceValue( mPingPongStrength, seed, pos... );
        return PingPong( this->GetSourceValue( mSource, seed, pos... ) * pingPongStrength );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<DomainAxisScale, SIMD> final : public virtual DomainAxisScale, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        size_t idx = 0;
        ((pos *= float32v( mScale[idx++] )), ...);

        return this->GetSourceValue( mSource, seed, pos... );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<AddDimension, SIMD> final : public virtual AddDimension, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        if constexpr( sizeof...(P) == (size_t)FastNoise::Dim::Count )
        {
            return this->GetSourceValue( mSource, seed, pos... );
        }
        else
        {
            return this->GetSourceValue( mSource, seed, pos..., this->GetSourceValue( mNewDimensionPosition, seed, pos... ) );
        }
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<RemoveDimension, SIMD> final : public virtual RemoveDimension, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    FS_FORCEINLINE float32v FS_VECTORCALL GenT( int32v seed, float32v x, float32v y ) const
    {
        return this->GetSourceValue( mSource, seed, x, y );
    }

    FS_FORCEINLINE float32v FS_VECTORCALL GenT( int32v seed, float32v x, float32v y, float32v z ) const
    {
        switch( mRemoveDimension )
        {
        case FastNoise::Dim::X:
            return this->GetSourceValue( mSource, seed, y, z );
        case FastNoise::Dim::Y:
            return this->GetSourceValue( mSource, seed, x, z );
        case FastNoise::Dim::Z:
            return this->GetSourceValue( mSource, seed, x, y );
        default:
            return this->GetSourceValue( mSource, seed, x, y, z );
        }
    }

    FS_FORCEINLINE float32v FS_VECTORCALL GenT( int32v seed, float32v x, float32v y, float32v z, float32v w ) const
    {
        switch( mRemoveDimension )
        {
        case FastNoise::Dim::X:
            return this->GetSourceValue( mSource, seed, y, z, w );
        case FastNoise::Dim::Y:
            return this->GetSourceValue( mSource, seed, x, z, w );
        case FastNoise::Dim::Z:
            return this->GetSourceValue( mSource, seed, x, y, w );
        case FastNoise::Dim::W:
            return this->GetSourceValue( mSource, seed, x, y, z );
        default:
            return this->GetSourceValue( mSource, seed, x, y, z, w );
        }
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<GeneratorCache, SIMD> final : public virtual GeneratorCache, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        static constexpr size_t kEntryCount = 4;

        // What a source was last evaluated at. One entry per source, so that caches used in turn don't evict each other
        struct alignas( 64 ) Entry
        {
            float value[int32v::ElementCount];
            std::int32_t seed[int32v::ElementCount];
            float pos[sizeof...( P )][int32v::ElementCount];
            const void* generator;
            std::uint32_t call; // See GenCallCount()
        };

        // TLS is not always aligned (compiler bug). Aligned by hand, a vector across two cache lines is slow to load right after it was stored
        thread_local static char EntryStorage[( kEntryCount + 1 ) * sizeof( Entry )];
        thread_local static std::uint32_t NextEntry;
        Entry* entries = reinterpret_cast<Entry*>( ( reinterpret_cast<uintptr_t>( EntryStorage ) + alignof( Entry ) - 1 ) & ~uintptr_t( alignof( Entry ) - 1 ) );

        const void* source = mSource.simdGeneratorPtr;
        const float32v arrayPos[] = { pos... };

        Entry* entry = std::find_if( entries, entries + kEntryCount, [source]( const Entry& e ) { return e.generator == source; } );

        if( entry == entries + kEntryCount )
        {
            entry = entries + NextEntry++ % kEntryCount;
        }
        else
        {
            bool isSame = entry->call == this->GenCallCount();
            isSame &= !FS::AnyMask( seed != FS::Load<int32v>( entry->seed ) );

            for( size_t i = 0; i < sizeof...( P ); i++ )
            {
                isSame &= !FS::AnyMask( arrayPos[i] != FS::Load<float32v>( entry->pos[i] ) );
            }

            if( isSame )
            {
                return FS::Load<float32v>( entry->value );
            }
        }

        // Stored before the source call, so that the seed and positions don't need preserving across it
        entry->generator = source;
        entry->call = this->GenCallCount();
        FS::Store( entry->seed, seed );

        for( size_t i = 0; i < sizeof...( P ); i++ )
        {
            FS::Store( entry->pos[i], arrayPos[i] );
        }

        float32v value = this->GetSourceValue( mSource, seed, pos... );

        // A cache nested in the source may have taken the entry
        if( entry->generator == source )
        {
            FS::Store( entry->value, value );
        }

        return value;
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<SignedSquareRoot, SIMD> final : public virtual SignedSquareRoot, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        float32v value = this->GetSourceValue( mSource, seed, pos... );
        
        return FastLengthSqrt( FS::Abs( value ) ) | FS::SignBit( value );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<Abs, SIMD> final : public virtual Abs, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    template<typename... P>
    FS_FORCEINLINE float32v GenT( int32v seed, P... pos ) const
    {
        float32v value = this->GetSourceValue( mSource, seed, pos... );
        
        return FS::Abs( value );
    }
};

template<FastSIMD::FeatureSet SIMD>
class FastSIMD::DispatchClass<DomainRotatePlane, SIMD> final : public virtual DomainRotatePlane, public DispatchClass<Generator, SIMD>
{
    FASTNOISE_IMPL_GEN_T;

    FS_FORCEINLINE void FS_VECTORCALL RotateCoords( PlaneRotationType rotationType, float32v& x, float32v& y, float32v& z ) const
    {
        float32v newX = x;
        float32v newY = y;
        float32v newZ = z;

        switch( rotationType )
        {
        case PlaneRotationType::ImproveXYPlanes:
        {
            float32v xy = x + y;
            float32v s2 = xy * float32v( -0.211324865405187f );
            newZ = z * float32v( 0.577350269189626f );
            newX = x + s2 - newZ;
            newY = y + s2 - newZ;
            newZ = newZ + xy * float32v( 0.577350269189626f );
        }
            break;

        case PlaneRotationType::ImproveXZPlanes:
        {
            float32v xz = x + z;
            float32v s2 = xz * float32v( -0.211324865405187f );
            newY = y * float32v( 0.577350269189626f );
            newX = x + s2 - newY;
            newZ = z + s2 - newY;
            newY = newY + xz * float32v( 0.577350269189626f );

        }
            break;
        }
        x = newX;
        y = newY;
        z = newZ;
    }

    FS_FORCEINLINE float32v FS_VECTORCALL GenT( int32v seed, float32v x, float32v y ) const
    {
        float32v z = 0;
        RotateCoords( PlaneRotationType::ImproveXYPlanes, x, y, z );

        return this->GetSourceValue( mSource, seed, x, y, z );
    }

    FS_FORCEINLINE float32v FS_VECTORCALL GenT( int32v seed, float32v x, float32v y, float32v z ) const
    {
        RotateCoords( mRotationType, x, y, z );
        return this->GetSourceValue( mSource, seed, x, y, z );
    }

    FS_FORCEINLINE float32v FS_VECTORCALL GenT( int32v seed, float32v x, float32v y, float32v z, float32v w ) const
    {
        RotateCoords( mRotationType, x, y, z );
        return this->GetSourceValue( mSource, seed, x, y, z, w );
    }
};
