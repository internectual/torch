#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cctype>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace TerrainRegisters {

inline int octavesFromDetail(const std::string& detail) {
    std::string value=detail;
    for (char& c:value) c=(char)std::tolower((unsigned char)c);
    if (value=="very low") return 1;
    if (value=="low") return 2;
    if (value=="high") return 4;
    if (value=="very high") return 5;
    return 3;
}

struct Grid {
    int width=0;
    int height=0;
    std::vector<float> samples;

    bool valid() const {
        return width>1&&height>1&&samples.size()==static_cast<size_t>(width)*height;
    }
    float& at(int x,int y) { return samples[static_cast<size_t>(y)*width+x]; }
    float at(int x,int y) const { return samples[static_cast<size_t>(y)*width+x]; }
};

class Noise2D {
public:
    void setSeed(uint32_t seed) {
        if (hasSeed&&seed==seed_) return;
        hasSeed=true;
        seed_=seed;
        int32_t randomSeed=static_cast<int32_t>(seed);
        for (int i=0;i<Size;++i) {
            permutation_[i]=i;
            for (int axis=0;axis<2;++axis)
                gradient_[i][axis]=randomFloat(randomSeed,-1.0f,1.0f);
            const float length=std::sqrt(gradient_[i][0]*gradient_[i][0]+
                                         gradient_[i][1]*gradient_[i][1]);
            gradient_[i][0]/=length;
            gradient_[i][1]/=length;
        }
        for (int i=Size-1;i>0;--i) {
            const int j=(int)(randomInt(randomSeed)%Size);
            std::swap(permutation_[i],permutation_[j]);
        }
        for (int i=0;i<Size+2;++i) {
            permutation_[Size+i]=permutation_[i];
            gradient_[Size+i]=gradient_[i];
        }
    }

    float value(float x,float y,int interval) {
        interval=std::max(1,interval);
        int bx0=(int)x&255,bx1=(bx0+1)&255;
        int by0=(int)y&255,by1=(by0+1)&255;
        const float rx0=x-(int)x,rx1=rx0-1.0f;
        const float ry0=y-(int)y,ry1=ry0-1.0f;
        bx0%=interval; bx1%=interval; by0%=interval; by1%=interval;
        const int i=permutation_[bx0],j=permutation_[bx1];
        const int b00=permutation_[i+by0],b10=permutation_[j+by0];
        const int b01=permutation_[i+by1],b11=permutation_[j+by1];
        const float sx=curve(rx0),sy=curve(ry0);
        const float a=lerp(sx,dot(gradient_[b00],rx0,ry0),dot(gradient_[b10],rx1,ry0));
        const float b=lerp(sx,dot(gradient_[b01],rx0,ry1),dot(gradient_[b11],rx1,ry1));
        return lerp(sy,a,b);
    }

    float turbulence(float x,float y,float frequency) {
        float total=0.0f;
        for (float freq=frequency;freq>=3.0f;freq*=0.5f)
            total+=std::fabs(value(freq*x,freq*y,(int)freq))/freq;
        return total;
    }
    static float seededRandomFloat(int32_t& seed,float low,float high) {
        return randomFloat(seed,low,high);
    }

private:
    static constexpr int Size=256;
    bool hasSeed=false;
    uint32_t seed_=0;
    std::array<int,Size*2+2> permutation_{};
    std::array<std::array<float,2>,Size*2+2> gradient_{};

    static constexpr int32_t S32Max=0x7fffffff;
    static constexpr int32_t Quotient=S32Max/16807;
    static constexpr int32_t Remainder=S32Max%16807;

    static uint32_t randomInt(int32_t& seed) {
        if (seed<=Quotient) seed=(seed*16807)%S32Max;
        else {
            const int32_t high=seed/Quotient,low=seed%Quotient;
            const int32_t test=16807*low-Remainder*high;
            seed=test>0?test:test+S32Max;
        }
        return (uint32_t)seed;
    }
    static float randomFloat(int32_t& seed,float low,float high) {
        return low+(high-low)*(float)randomInt(seed)*(1.0f/2147483647.0f);
    }
    static float curve(float t) { return t*t*(3.0f-2.0f*t); }
    static float lerp(float t,float a,float b) { return a+t*(b-a); }
    static float dot(const std::array<float,2>& gradient,float x,float y) {
        return x*gradient[0]+y*gradient[1];
    }
};

class Context {
public:
    int width=256,height=256,tileSize=1;
    float minHeight=0.0f,heightRange=1.0f,waterPercent=0.0f;
    float shiftX=0.0f,shiftY=0.0f;
    float cameraX=0.0f,cameraY=0.0f,cameraZ=0.0f;
    std::vector<std::string> materialSources,materialNames;
    std::unordered_map<std::string,Grid> registers;
    Noise2D noise;

    bool setInfo(int blockSize,int tile,float minimum,float range,float water) {
        if (blockSize<2||blockSize>1024||tile<1||tile>blockSize||
            !std::isfinite(minimum)||!std::isfinite(range)||range<=0.0f||!std::isfinite(water))
            return false;
        width=height=blockSize;
        tileSize=tile;
        minHeight=minimum;
        heightRange=range;
        waterPercent=std::clamp(water,0.0f,100.0f);
        for (auto& [name,grid]:registers) {
            (void)name;
            resize(grid);
        }
        return true;
    }

    Grid& ensure(const std::string& name) {
        Grid& grid=registers[name];
        if (!grid.valid()||grid.width!=width||grid.height!=height) resize(grid);
        return grid;
    }
    Grid* find(const std::string& name) {
        const auto it=registers.find(name);
        return it==registers.end()||!it->second.valid()?nullptr:&it->second;
    }
    const Grid* find(const std::string& name) const {
        const auto it=registers.find(name);
        return it==registers.end()||!it->second.valid()?nullptr:&it->second;
    }
    bool setMaterials(std::vector<std::string> sources,std::vector<std::string> names) {
        if (sources.empty()||sources.size()!=names.size()||sources.size()>6) return false;
        for (size_t i=0;i<sources.size();++i)
            if (sources[i].empty()||names[i].empty()||!find(sources[i])) return false;
        materialSources=std::move(sources);
        materialNames=std::move(names);
        return true;
    }
    void clear(const std::string& name) {
        const auto found=registers.find(name);
        if (found==registers.end()) return;
        std::fill(found->second.samples.begin(),found->second.samples.end(),0.0f);
        for (size_t i=materialSources.size();i>0;--i) {
            if (materialSources[i-1]!=name) continue;
            materialSources.erase(materialSources.begin()+(std::ptrdiff_t)(i-1));
            if (i-1<materialNames.size()) materialNames.erase(materialNames.begin()+(std::ptrdiff_t)(i-1));
        }
    }

    bool fillFBm(const std::string& name,int frequency,float roughness,int octaves,uint32_t seed) {
        if (!std::isfinite(roughness)||octaves<1) return false;
        uint32_t interval=std::clamp((uint32_t)frequency,1u,128u);
        const float h=1.0f-std::clamp(roughness,0.0f,1.0f);
        octaves=std::clamp(octaves,1,5);
        noise.setSeed(seed);
        Grid& out=ensure(name);
        std::fill(out.samples.begin(),out.samples.end(),0.0f);
        float exponents[6]{};
        float spectralFrequency=1.0f;
        for (int octave=0;octave<=octaves;++octave) {
            exponents[octave]=std::pow(spectralFrequency,-h);
            spectralFrequency*=2.0f;
        }
        float scale=(float)interval/(float)width;
        for (int octave=0;octave<octaves;++octave) {
            const float exponent=exponents[octave];
            for (int y=0;y<height;++y) for (int x=0;x<width;++x)
                out.at(x,y)+=noise.value((float)x*scale,(float)y*scale,interval)*exponent;
            scale*=2.0f;
            interval*=2;
        }
        return true;
    }

    bool fillRigid(const std::string& name,int frequency,float roughness,int octaves,uint32_t seed) {
        if (!std::isfinite(roughness)||octaves<1) return false;
        uint32_t interval=std::clamp((uint32_t)frequency,1u,128u);
        const float h=1.0f-std::clamp(roughness,0.0f,1.0f);
        octaves=std::clamp(octaves,1,5);
        noise.setSeed(seed);
        Grid& output=ensure(name);
        Grid signal=output;
        float exponents[6]{};
        float spectralFrequency=1.0f;
        for (int octave=0;octave<=octaves;++octave) {
            exponents[octave]=std::pow(spectralFrequency,-h);
            spectralFrequency*=2.0f;
        }
        float scale=(float)interval/(float)width;
        for (int y=0;y<height;++y) for (int x=0;x<width;++x) {
            float value=1.0f-std::fabs(noise.value((float)x*scale,(float)y*scale,interval));
            value*=value+0.1f;
            output.at(x,y)=signal.at(x,y)=value;
        }
        for (int octave=1;octave<octaves;++octave) {
            scale*=2.0f;
            interval*=2;
            const float exponent=exponents[octave];
            for (int y=0;y<height;++y) for (int x=0;x<width;++x) {
                const float weight=std::clamp(signal.at(x,y)*2.0f,0.0f,1.0f);
                float value=1.0f-std::fabs(noise.value((float)x*scale,(float)y*scale,interval));
                value*=value+0.2f;
                value*=weight;
                output.at(x,y)+=value*exponent;
                signal.at(x,y)=value;
            }
        }
        for (float& sample:output.samples) sample=(sample-1.0f)*0.5f;
        return true;
    }

    bool scale(const std::string& src,const std::string& dst,float minimum,float maximum) {
        const Grid* input=find(src);
        if (!input||!std::isfinite(minimum)||!std::isfinite(maximum)||maximum<minimum) return false;
        const auto [lo,hi]=std::minmax_element(input->samples.begin(),input->samples.end());
        Grid& output=ensure(dst);
        const float span=*hi-*lo;
        const float factor=(maximum-minimum)/span;
        for (size_t i=0;i<output.samples.size();++i)
            output.samples[i]=(input->samples[i]-*lo)*factor+minimum;
        return true;
    }

    bool blend(const std::string& a,const std::string& b,const std::string& dst,float factor,int operation) {
        const Grid* left=find(a); const Grid* right=find(b);
        if (!left||!right||!std::isfinite(factor)||operation<0||operation>4) return false;
        const auto [leftMin,leftMax]=std::minmax_element(left->samples.begin(),left->samples.end());
        const auto [rightMin,rightMax]=std::minmax_element(right->samples.begin(),right->samples.end());
        const float leftScale=(float)width/(*leftMax-*leftMin)*factor;
        const float rightScale=(float)width/(*rightMax-*rightMin)*(1.0f-factor);
        const Grid leftSource=*left,rightSource=*right;
        Grid& output=ensure(dst);
        for (size_t i=0;i<output.samples.size();++i) {
            const float x=(leftSource.samples[i]-*leftMin)*leftScale;
            const float y=(rightSource.samples[i]-*rightMin)*rightScale;
            float result=0.0f;
            switch (operation) {
                case 0: result=x+y; break;
                case 1: result=x-y; break;
                case 2: result=std::max(x,y); break;
                case 3: result=x+y; break; // Retail's min case falls through to add.
                default: result=x*y; break;
            }
            output.samples[i]=result;
        }
        return true;
    }

    bool smooth(const std::string& src,const std::string& dst,float factor,int iterations) {
        const Grid* input=find(src);
        if (!input||!std::isfinite(factor)||iterations<0||iterations>128) return false;
        Grid current=*input,next=*input;
        factor=std::clamp(factor,0.0f,1.0f);
        for (int iteration=0;iteration<iterations;++iteration) {
            for (int y=0;y<height;++y) for (int x=0;x<width;++x) {
                float neighbors=0.0f;
                for (int dy=-1;dy<=1;++dy) for (int dx=-1;dx<=1;++dx) {
                    if (dx==0&&dy==0) continue;
                    const int nx=wrap(x+dx,width);
                    const int ny=wrap(y+dy,height);
                    const float weight=(dx==0||dy==0)?(1.0f/6.0f):(1.0f/12.0f);
                    neighbors+=current.at(nx,ny)*weight;
                }
                const float center=current.at(x,y);
                next.at(x,y)=center+(neighbors-center)*factor;
            }
            current.samples.swap(next.samples);
        }
        ensure(dst)=std::move(current);
        return true;
    }

    bool smoothRidges(const std::string& src,const std::string& dst,float factor,int iterations) {
        const Grid* input=find(src);
        if (!input||!std::isfinite(factor)||iterations<0||iterations>128) return false;
        Grid current=*input,next=*input;
        factor=std::clamp(factor,0.0f,1.0f);
        const auto [minimum,maximum]=std::minmax_element(current.samples.begin(),current.samples.end());
        const float ridgeThreshold=(*maximum-*minimum)*(waterPercent*0.01f);
        for (int iteration=0;iteration<iterations;++iteration) {
            for (int y=0;y<height;++y) for (int x=0;x<width;++x) {
                const float center=current.at(x,y);
                float weighted=0.0f,average=0.0f;
                for (int dy=-1;dy<=1;++dy) for (int dx=-1;dx<=1;++dx) {
                    if (dx==0&&dy==0) continue;
                    const float sample=current.at(wrap(x+dx,width),wrap(y+dy,height));
                    average+=sample;
                    weighted+=sample*((dx==0||dy==0)?(1.0f/6.0f):(1.0f/12.0f));
                }
                if (std::fabs(average*0.125f-center)>=ridgeThreshold)
                    next.at(x,y)=center+(weighted-center)*factor;
                else next.at(x,y)=center;
            }
            current.samples.swap(next.samples);
        }
        ensure(dst)=std::move(current);
        return true;
    }

    bool smoothWater(const std::string& src,const std::string& dst,float factor,int iterations) {
        const Grid* input=find(src);
        if (!input||!std::isfinite(factor)||iterations<0||iterations>128) return false;
        Grid current=*input,next=*input;
        const auto [minimum,maximum]=std::minmax_element(current.samples.begin(),current.samples.end());
        const float water=*minimum+(*maximum-*minimum)*(waterPercent*0.01f);
        factor=std::clamp(factor,0.0f,1.0f);
        for (int iteration=0;iteration<iterations;++iteration) {
            next.samples=current.samples;
            for (int y=0;y<height;++y) for (int x=0;x<width;++x) {
                const float value=current.at(x,y);
                if (value>water) continue;
                float neighbors=0.0f;
                for (int dy=-1;dy<=1;++dy) for (int dx=-1;dx<=1;++dx) {
                    if (dx==0&&dy==0) continue;
                    const int nx=wrap(x+dx,width);
                    const int ny=wrap(y+dy,height);
                    const float weight=(dx==0||dy==0)?(1.0f/6.0f):(1.0f/12.0f);
                    neighbors+=current.at(nx,ny)*weight;
                }
                next.at(x,y)=value+(neighbors-value)*factor;
            }
            current.samples.swap(next.samples);
        }
        ensure(dst)=std::move(current);
        return true;
    }

    bool filter(const std::string& src,const std::string& dst,const std::vector<float>& kernel) {
        const Grid* input=find(src);
        if (!input||kernel.empty()) return false;
        for (float weight:kernel) {
            if (!std::isfinite(weight)) return false;
        }
        const Grid source=*input;
        const auto [minimum,maximum]=std::minmax_element(source.samples.begin(),source.samples.end());
        const float span=*maximum-*minimum;
        Grid& output=ensure(dst);
        for (size_t i=0;i<output.samples.size();++i) {
            const float normalized=span>1e-12f?(source.samples[i]-*minimum)/span:0.0f;
            output.samples[i]=sampleFilter(kernel,normalized)*(*maximum)+*minimum;
        }
        return true;
    }

    bool fillSinus(const std::string& name,const std::vector<float>& filter,uint32_t seed) {
        if (std::any_of(filter.begin(),filter.end(),[](float value) { return !std::isfinite(value); }))
            return false;
        Grid& out=ensure(name);
        noise.setSeed(seed);
        int32_t randomSeed=static_cast<int32_t>(seed);
        std::fill(out.samples.begin(),out.samples.end(),0.0f);
        constexpr float TwoPi=6.28318530717958647692f;
        constexpr int iterations=31;
        const float inverseSize=1.0f/(float)width;
        for (int octave=0;octave<iterations;octave+=2) {
            const float period=TwoPi*(float)(octave+1)*inverseSize;
            const float amplitude=sampleFilter(filter,(float)octave/(float)(iterations-1));
            const float xOffset=Noise2D::seededRandomFloat(randomSeed,0.0f,TwoPi);
            const float yOffset=Noise2D::seededRandomFloat(randomSeed,0.0f,TwoPi);
            const int interval=octave+2;
            const float frequencyScale=inverseSize*(float)interval;
            for (int y=0;y<height;++y) {
                const float cosine=std::cos((float)y*period+yOffset);
                for (int x=0;x<width;++x) {
                    const float sine=std::sin((float)x*period+xOffset);
                    out.at(x,y)+=amplitude*(sine+cosine)*
                        noise.value((float)x*frequencyScale,(float)y*frequencyScale,interval);
                }
            }
        }
        return true;
    }

    bool fillCanyon(const std::string& name,uint32_t frequency,float turbulence,uint32_t seed) {
        if (!std::isfinite(turbulence)) return false;
        noise.setSeed(seed);
        Grid& out=ensure(name);
        const float amount=turbulence*40.0f;
        constexpr float TwoPi=6.28318530717958647692f;
        for (int y=0;y<height;++y) {
            const float fy=(float)y/(float)height;
            for (int x=0;x<width;++x) {
                const float fx=(float)x/(float)width;
                const float warp=noise.turbulence(fx,fy,32.0f)*amount;
                out.at(x,y)=std::cos(fx*TwoPi*(float)frequency+warp);
            }
        }
        return true;
    }

    bool turbulence(const std::string& src,const std::string& dst,float factor,float radius) {
        const Grid* input=find(src);
        if (!input||!std::isfinite(factor)||!std::isfinite(radius)) return false;
        if (factor==0.0f||radius==0.0f) {
            ensure(dst)=*input;
            return true;
        }
        const Grid source=*input;
        Grid& output=ensure(dst);
        const float amount=factor*20.0f;
        const float coordinateScale=1.0f/(float)width;
        for (int y=0;y<height;++y) for (int x=0;x<width;++x) {
            const float fx=(float)x*coordinateScale,fy=(float)y*coordinateScale;
            const float disturbance=noise.turbulence(fx,fy,32.0f)*amount;
            const float dx=radius*std::sin(disturbance),dy=radius*std::cos(disturbance);
            output.at(x,y)=source.at(wrap((int)((float)x+dx),width),wrap((int)((float)y+dy),height));
        }
        return true;
    }

    bool distort(const std::string& src,const std::string& dst,float factor,const std::string& distortion) {
        const Grid* input=find(src); const Grid* warp=find(distortion);
        if (!input||!warp||!std::isfinite(factor)) return false;
        const Grid source=*input,field=*warp;
        Grid& output=ensure(dst);
        for (int y=0;y<height;++y) for (int x=0;x<width;++x) {
            const float amount=(field.at(x,y)-0.5f)*factor;
            output.at(x,y)=sample(source,x+amount*width,y+amount*height);
        }
        return true;
    }

    bool erodeThermal(const std::string& src,const std::string& dst,float talus,float materialLoss,int iterations) {
        const Grid* input=find(src);
        if (!input||!std::isfinite(talus)||!std::isfinite(materialLoss)||iterations<0||heightRange<=0.0f||tileSize<=0)
            return false;
        if (iterations==0) { ensure(dst)=*input; return true; }
        Grid current=*input;
        const auto [minimum,maximum]=std::minmax_element(current.samples.begin(),current.samples.end());
        const float conservation=1.0f-std::clamp(materialLoss,0.0f,100.0f)*0.01f;
        // This mirrors the retail line `slope = clamp(conservation)`.
        const float slopeRadians=std::clamp(conservation,0.0f,89.0f)*0.01745329251994329577f;
        const float talusHeight=std::tan(slopeRadians)*(float)tileSize*(*maximum-*minimum)/heightRange;
        std::vector<float> rubble(current.samples.size(),0.0f);
        for (int iteration=0;iteration<iterations;++iteration) {
            std::fill(rubble.begin(),rubble.end(),0.0f);
            for (int y=0;y<height;++y) for (int x=0;x<width;++x) {
                const float heightAtCell=current.at(x,y);
                const size_t cell=(size_t)y*width+x;
                for (int dy=-1;dy<=1;++dy) for (int dx=-1;dx<=1;++dx) {
                    if (dx==0||dy==0) continue;
                    const int nx=wrap(x+dx,width),ny=wrap(y+dy,height);
                    const size_t neighbor=(size_t)ny*width+nx;
                    const float delta=current.samples[neighbor]-heightAtCell;
                    if (delta>talusHeight) {
                        const float amount=0.1f*(delta-talusHeight);
                        rubble[neighbor]-=amount;
                        rubble[cell]+=amount*conservation;
                    }
                }
            }
            for (size_t i=0;i<current.samples.size();++i) current.samples[i]+=rubble[i];
        }
        ensure(dst)=std::move(current);
        return true;
    }

    bool erodeHydraulic(const std::string& src,const std::string& dst,int iterations,
                        const std::vector<float>& filter) {
        const Grid* input=find(src);
        (void)filter; // T2's erodeHydraulic ignores its Filter argument.
        if (!input||iterations<0) return false;
        if (iterations==0) { ensure(dst)=*input; return true; }
        Grid current=*input;
        const auto [minimum,maximum]=std::minmax_element(current.samples.begin(),current.samples.end());
        std::vector<size_t> runoff(current.samples.size());
        for (int iteration=0;iteration<iterations;++iteration) {
            for (int y=0;y<height;++y) for (int x=0;x<width;++x) {
                const size_t index=(size_t)y*width+x;
                runoff[index]=index;
                float maxDelta=0.0f;
                for (int dy=-1;dy<=1;++dy) for (int dx=-1;dx<=1;++dx) {
                    if (dx==0||dy==0) continue;
                    const size_t neighbor=(size_t)wrap(y+dy,height)*width+wrap(x+dx,width);
                    float delta=current.samples[index]-current.samples[neighbor];
                    delta*=1.414213562f;
                    if (delta>maxDelta) {
                        maxDelta=delta;
                        runoff[index]=neighbor;
                    }
                }
            }
            const float range=*maximum-*minimum;
            for (size_t i=0;i<current.samples.size();++i) {
                float& source=current.samples[i];
                float& destination=current.samples[runoff[i]];
                const float delta=source-destination;
                if (delta<=0.0f) continue;
                const float altitude=range>1e-12f?(source-*minimum)/range:0.0f;
                const float amount=delta*(0.1f*(1.0f-altitude));
                source-=amount;
                destination+=amount;
            }
        }
        ensure(dst)=std::move(current);
        return true;
    }

    static float sampleFilter(const std::vector<float>& filter,float input) {
        if (filter.size()<2) return 0.0f;
        const float position=std::clamp(input,0.0f,1.0f)*(float)(filter.size()-1);
        const size_t lower=(size_t)position;
        const size_t upper=std::min(lower+1,filter.size()-1);
        const float t=position-(float)lower;
        const float p1=filter[lower],p2=filter[upper];
        const float p0=lower?filter[lower-1]:(2.0f*p1-p2);
        const float p3=upper+1<filter.size()?filter[upper+1]:(2.0f*p2-p1);
        const float t2=t*t,t3=t2*t;
        const float tangent1=(p2-p0)*0.5f,tangent2=(p3-p1)*0.5f;
        const float value=(2.0f*t3-3.0f*t2+1.0f)*p1+(-2.0f*t3+3.0f*t2)*p2+
                          (t3-2.0f*t2+t)*tangent1+(t3-t2)*tangent2;
        return std::clamp(value,0.0f,1.0f);
    }

    bool maskHeight(const std::string& src,const std::string& dst,const std::vector<float>& filter) {
        const Grid* input=find(src);
        if (!input||std::any_of(filter.begin(),filter.end(),[](float value) { return !std::isfinite(value); }))
            return false;
        const Grid source=*input;
        const auto [minimum,maximum]=std::minmax_element(source.samples.begin(),source.samples.end());
        const float span=*maximum-*minimum;
        Grid& output=ensure(dst);
        for (size_t i=0;i<output.samples.size();++i) {
            const float normalized=span>1e-12f?(source.samples[i]-*minimum)/span:0.0f;
            output.samples[i]=sampleFilter(filter,normalized);
        }
        return true;
    }

    bool maskSlope(const std::string& src,const std::string& dst,const std::vector<float>& filter) {
        const Grid* input=find(src);
        if (!input||std::any_of(filter.begin(),filter.end(),[](float value) { return !std::isfinite(value); }))
            return false;
        const Grid source=*input;
        Grid& output=ensure(dst);
        const auto [minimum,maximum]=std::minmax_element(source.samples.begin(),source.samples.end());
        const float sourceRange=*maximum-*minimum;
        const float inverseRootTwo=0.7071067811865475244f;
        for (int y=0;y<height;++y) for (int x=0;x<width;++x) {
            const float center=source.at(x,y);
            float largestSlope=0.0f;
            if (sourceRange>1e-12f&&tileSize>0) {
                for (int dy=-1;dy<=1;++dy) for (int dx=-1;dx<=1;++dx) {
                    if (dx==0&&dy==0) continue;
                    const float delta=std::fabs(source.at(wrap(x+dx,width),wrap(y+dy,height))-center);
                    const float directional=delta*((dx!=0&&dy!=0)?inverseRootTwo:1.0f);
                    largestSlope=std::max(largestSlope,directional);
                }
                const float rise=largestSlope*heightRange/sourceRange;
                const float normalizedAngle=std::atan2(rise,(float)tileSize)*(2.0f/3.14159265358979323846f);
                output.at(x,y)=sampleFilter(filter,std::pow(normalizedAngle,1.5f));
            } else output.at(x,y)=sampleFilter(filter,0.0f);
        }
        return true;
    }

    bool maskWater(const std::string& src,const std::string& dst) {
        const Grid* input=find(src);
        if (!input) return false;
        const Grid source=*input;
        const auto [minimum,maximum]=std::minmax_element(source.samples.begin(),source.samples.end());
        const float span=*maximum-*minimum;
        Grid& output=ensure(dst);
        const float level=waterPercent*0.01f;
        for (size_t i=0;i<output.samples.size();++i) {
            const float normalized=span>1e-12f?(source.samples[i]-*minimum)/span:0.0f;
            output.samples[i]=normalized>level?0.0f:1.0f;
        }
        return true;
    }

    bool mergeMasks(const std::vector<std::string>& sources,const std::string& dst) {
        for (const auto& name:sources) if (!find(name)) return false;
        std::vector<Grid> inputs;
        inputs.reserve(sources.size());
        for (const auto& name:sources) inputs.push_back(*find(name));
        Grid& output=ensure(dst);
        if (inputs.empty()) {
            std::fill(output.samples.begin(),output.samples.end(),0.0f);
            return true;
        }
        std::fill(output.samples.begin(),output.samples.end(),1.0f);
        for (const auto& source:inputs) {
            for (size_t i=0;i<output.samples.size();++i)
                output.samples[i]*=source.samples[i];
        }
        return true;
    }

    static uint32_t hash(int x,int y,uint32_t seed) {
        uint32_t n=static_cast<uint32_t>(x)*0x8da6b343u ^ static_cast<uint32_t>(y)*0xd8163841u ^ seed;
        n^=n>>13; n*=0x85ebca6bu; n^=n>>16; n*=0xc2b2ae35u; n^=n>>16;
        return n;
    }
    static float valueNoise(float x,float y,uint32_t seed) {
        const int ix=static_cast<int>(std::floor(x)),iy=static_cast<int>(std::floor(y));
        const float tx=smoothstep(x-ix),ty=smoothstep(y-iy);
        const float a=unit(hash(ix,iy,seed)),b=unit(hash(ix+1,iy,seed));
        const float c=unit(hash(ix,iy+1,seed)),d=unit(hash(ix+1,iy+1,seed));
        return (a+(b-a)*tx)+((c+(d-c)*tx)-(a+(b-a)*tx))*ty;
    }
    static int wrap(int value,int size) { value%=size; return value<0?value+size:value; }
    static float unit(uint32_t value) { return static_cast<float>(value>>8)*(1.0f/16777215.0f); }
    static float smoothstep(float value) { return value*value*(3.0f-2.0f*value); }

private:
    static float sample(const Grid& grid,float x,float y) {
        const int x0=static_cast<int>(std::floor(x)),y0=static_cast<int>(std::floor(y));
        const float tx=x-x0,ty=y-y0;
        const float a=grid.at(wrap(x0,grid.width),wrap(y0,grid.height));
        const float b=grid.at(wrap(x0+1,grid.width),wrap(y0,grid.height));
        const float c=grid.at(wrap(x0,grid.width),wrap(y0+1,grid.height));
        const float d=grid.at(wrap(x0+1,grid.width),wrap(y0+1,grid.height));
        return (a+(b-a)*tx)+((c+(d-c)*tx)-(a+(b-a)*tx))*ty;
    }
    void resize(Grid& grid) {
        grid.width=width; grid.height=height;
        grid.samples.assign(static_cast<size_t>(width)*height,0.0f);
    }
};

inline bool applyHeightBrush(std::vector<float>& heights,int size,const std::string& action,
                             float centerX,float centerY,float brushWidth,float brushHeight,
                             float amount,const std::string& brushType) {
    if (size<2||heights.size()!=static_cast<size_t>(size)*size||
        !std::isfinite(centerX)||!std::isfinite(centerY)||!std::isfinite(brushWidth)||
        !std::isfinite(brushHeight)||!std::isfinite(amount)) return false;
    const std::string op=action;
    const bool raise=op.find("raise")!=std::string::npos;
    const bool lower=op.find("lower")!=std::string::npos;
    const bool smooth=op.find("smooth")!=std::string::npos;
    const bool flatten=op.find("flatten")!=std::string::npos;
    const bool setHeight=op=="setheight";
    const bool scale=op=="scaleheight";
    if (!raise&&!lower&&!smooth&&!flatten&&!setHeight&&!scale) return false;
    centerX=std::clamp(centerX,0.0f,static_cast<float>(size-1));
    centerY=std::clamp(centerY,0.0f,static_cast<float>(size-1));
    const float rx=std::clamp(brushWidth,1.0f,static_cast<float>(size)*2.0f)*0.5f;
    const float ry=std::clamp(brushHeight,1.0f,static_cast<float>(size)*2.0f)*0.5f;
    const std::vector<float> original=heights;
    const int cx=std::clamp(static_cast<int>(std::lround(centerX)),0,size-1);
    const int cy=std::clamp(static_cast<int>(std::lround(centerY)),0,size-1);
    const float target=original[static_cast<size_t>(cy)*size+cx];
    for (int y=std::max(0,static_cast<int>(std::floor(centerY-ry)));
         y<=std::min(size-1,static_cast<int>(std::ceil(centerY+ry)));++y)
        for (int x=std::max(0,static_cast<int>(std::floor(centerX-rx)));
             x<=std::min(size-1,static_cast<int>(std::ceil(centerX+rx)));++x) {
            const float dx=(x-centerX)/rx,dy=(y-centerY)/ry;
            const float distance=brushType=="box"?0.0f:std::sqrt(dx*dx+dy*dy);
            if (brushType!="box"&&distance>1.0f) continue;
            const float weight=brushType=="box"?1.0f:std::max(0.0f,1.0f-distance);
            const size_t index=static_cast<size_t>(y)*size+x;
            if (raise) heights[index]+=amount*weight;
            else if (lower) heights[index]-=amount*weight;
            else if (setHeight) heights[index]=original[index]+(amount-original[index])*weight;
            else if (scale) heights[index]=original[index]*amount;
            else if (flatten) heights[index]+=(target-original[index])*weight;
            else {
                float sum=0.0f; int count=0;
                for (int oy=-1;oy<=1;++oy) for (int ox=-1;ox<=1;++ox) {
                    const int sx=x+ox,sy=y+oy;
                    if (sx<0||sy<0||sx>=size||sy>=size) continue;
                    sum+=original[static_cast<size_t>(sy)*size+sx]; ++count;
                }
                if (count) heights[index]+=(sum/count-original[index])*weight;
            }
        }
    return true;
}

inline bool paintMaterialBrush(std::vector<uint8_t>& first,std::vector<uint8_t>& second,int size,int layer,
                               float centerX,float centerY,float brushWidth,float brushHeight,
                               float strength,const std::string& brushType,bool erase=false) {
    if (size<2||layer<0||layer>=6||!std::isfinite(centerX)||!std::isfinite(centerY)||
        !std::isfinite(brushWidth)||!std::isfinite(brushHeight)||!std::isfinite(strength)) return false;
    const size_t pixels=(size_t)size*size;
    if (first.size()!=pixels*4) {
        first.assign(pixels*4,0);
        for (size_t i=0;i<pixels;++i) first[i*4]=255;
    }
    if (second.size()!=pixels*4) second.assign(pixels*4,0);
    centerX=std::clamp(centerX,0.0f,(float)size-1.0f);
    centerY=std::clamp(centerY,0.0f,(float)size-1.0f);
    const float rx=std::clamp(brushWidth,1.0f,(float)size*2.0f)*0.5f;
    const float ry=std::clamp(brushHeight,1.0f,(float)size*2.0f)*0.5f;
    const int channel=layer<4?layer:layer-4;
    auto& targetMap=layer<4?first:second;
    for (int y=std::max(0,(int)std::floor(centerY-ry));y<=std::min(size-1,(int)std::ceil(centerY+ry));++y)
        for (int x=std::max(0,(int)std::floor(centerX-rx));x<=std::min(size-1,(int)std::ceil(centerX+rx));++x) {
            const float dx=(x-centerX)/rx,dy=(y-centerY)/ry;
            const float distance=brushType=="box"?0.0f:std::sqrt(dx*dx+dy*dy);
            if (brushType!="box"&&distance>1.0f) continue;
            const float blend=std::clamp(strength*(brushType=="box"?1.0f:1.0f-distance),0.0f,1.0f);
            const size_t offset=((size_t)y*size+x)*4;
            const uint8_t prior=targetMap[offset+channel];
            targetMap[offset+channel]=static_cast<uint8_t>(std::lround(erase?prior*(1.0f-blend):prior+(255-prior)*blend));
            std::array<uint8_t*,6> channels={&first[offset],&first[offset+1],&first[offset+2],&first[offset+3],
                                                &second[offset],&second[offset+1]};
            uint32_t total=0;
            for (int i=0;i<6;++i) {
                if (i!=layer) *channels[i]=static_cast<uint8_t>(std::lround(*channels[i]*(1.0f-blend)));
                total+=*channels[i];
            }
            if (total>0) for (uint8_t* value:channels) *value=static_cast<uint8_t>(std::min(255u,(uint32_t)*value*255u/total));
        }
    return true;
}

inline bool mirrorTerrainOctant(std::vector<float>& heights,std::vector<uint8_t>& emptySquares,
                                std::vector<uint8_t>& material0,std::vector<uint8_t>& material1,
                                int size,int octant,std::vector<uint8_t>* modifiedSquares=nullptr,
                                std::vector<uint8_t>* materialGroups=nullptr) {
    if (size<2||heights.size()!=(size_t)size*size) return false;
    const int index=octant&7;
    const int flags=(index&3)|((index&4)?0xcu:0);
    const int last=size-1;
    int sourceX=(flags&8)?last:0,sourceY=(flags&2)?last:0;
    int targetX=(flags&4)?last:0,targetY=(flags&1)?last:0;
    const int width=((flags&1)==0&&(flags&2)==0)?size/2:size;
    const int height=((flags&0xc)==0)?size/2:size;
    const int sourceStepX=(flags&8)?-1:1,sourceStepY=(flags&2)?-1:1;
    const int targetStepX=(flags&4)?-1:1,targetStepY=(flags&1)?-1:1;
    const bool rotate=(flags&1)!=0;
    const int columns=std::max(1,width-(rotate?1:0));
    const auto oldHeights=heights;
    const auto oldEmpty=emptySquares;
    const auto oldModified=modifiedSquares?*modifiedSquares:std::vector<uint8_t>{};
    const auto oldGroups=materialGroups?*materialGroups:std::vector<uint8_t>{};
    const auto old0=material0,old1=material1;
    auto copyPixel=[&](int sx,int sy,int dx,int dy) {
        if (sx<0||sy<0||dx<0||dy<0||sx>=size||sy>=size||dx>=size||dy>=size) return;
        const size_t source=(size_t)sy*size+sx,destination=(size_t)dy*size+dx;
        heights[destination]=oldHeights[source];
        if (oldEmpty.size()==heights.size()) emptySquares[destination]=oldEmpty[source];
        if (modifiedSquares&&oldModified.size()==heights.size()) (*modifiedSquares)[destination]=oldModified[source];
        if (materialGroups&&oldGroups.size()==heights.size()) (*materialGroups)[destination]=oldGroups[source];
        const size_t srcOffset=source*4,dstOffset=destination*4;
        if (old0.size()==heights.size()*4)
            std::copy_n(old0.begin()+static_cast<std::ptrdiff_t>(srcOffset),4,material0.begin()+static_cast<std::ptrdiff_t>(dstOffset));
        if (old1.size()==heights.size()*4)
            std::copy_n(old1.begin()+static_cast<std::ptrdiff_t>(srcOffset),4,material1.begin()+static_cast<std::ptrdiff_t>(dstOffset));
    };
    for (int row=0;row<height;++row) for (int column=0;column<columns;++column) {
        const int sx=sourceX+sourceStepX*column,sy=sourceY+sourceStepY*row;
        const int dx=rotate?targetX+targetStepX*row:targetX+targetStepX*column;
        const int dy=rotate?targetY+targetStepY*column:targetY+targetStepY*row;
        copyPixel(sx,sy,dx,dy);
    }
    return true;
}

} // namespace TerrainRegisters
