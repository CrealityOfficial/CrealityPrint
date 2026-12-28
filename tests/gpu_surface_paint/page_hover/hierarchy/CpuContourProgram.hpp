#pragma once
// Same shader helper path for ordinary and opt-in diagnostic programs.
std::string read(const std::string& p){std::ifstream f(p,std::ios::binary);if(!f)throw std::runtime_error("hover shader unavailable: "+p);std::ostringstream s;s<<f.rdbuf();return s.str();}
GLuint compile(GLenum kind,const std::string& text,cpu_sparse::ShaderCosts* costs=nullptr){
    cpu_sparse::ScopedPipelineCost<cpu_sparse::ShaderCosts> phase(costs,&cpu_sparse::ShaderCosts::compile);
    GLuint s=glCreateShader(kind);const char* p=text.c_str();glShaderSource(s,1,&p,nullptr);glCompileShader(s);
    GLint ok=0;glGetShaderiv(s,GL_COMPILE_STATUS,&ok);if(!ok){std::array<char,16384> log{};glGetShaderInfoLog(s,GLsizei(log.size()),nullptr,log.data());glDeleteShader(s);throw std::runtime_error(log.data());}return s;
}
GLuint program(std::initializer_list<std::pair<GLenum,std::string>> stages,cpu_sparse::ShaderCosts* costs=nullptr,bool capture_vertices=false){
    GLuint p=0;
    {cpu_sparse::ScopedPipelineCost<cpu_sparse::ShaderCosts> phase(costs,&cpu_sparse::ShaderCosts::setup);p=glCreateProgram();}
    try {
        for(const auto& stage:stages) {
            GLuint s=compile(stage.first,stage.second,costs);
            cpu_sparse::ScopedPipelineCost<cpu_sparse::ShaderCosts> phase(costs,&cpu_sparse::ShaderCosts::setup);
            glAttachShader(p,s);glDeleteShader(s);
        }
        if(capture_vertices) {
            cpu_sparse::ScopedPipelineCost<cpu_sparse::ShaderCosts> phase(costs,&cpu_sparse::ShaderCosts::setup);
            if(!glTransformFeedbackVaryings)throw std::runtime_error("CPU contour transform feedback linkage unavailable");
            const char* varyings[]={"gl_Position","clipped"};
            glTransformFeedbackVaryings(p,2,varyings,GL_INTERLEAVED_ATTRIBS);
        }
        {
            cpu_sparse::ScopedPipelineCost<cpu_sparse::ShaderCosts> phase(costs,&cpu_sparse::ShaderCosts::link);
            glLinkProgram(p);
            GLint ok=0;glGetProgramiv(p,GL_LINK_STATUS,&ok);
            if(!ok){std::array<char,16384> log{};glGetProgramInfoLog(p,GLsizei(log.size()),nullptr,log.data());throw std::runtime_error(log.data());}
        }
        return p;
    }catch(...){glDeleteProgram(p);throw;}
}
