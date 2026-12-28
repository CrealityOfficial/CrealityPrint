#ifndef slic3r_GLTexture_hpp_
#define slic3r_GLTexture_hpp_

#include <atomic>
#include <string>
#include <vector>
#include <thread>

#include <wx/colour.h>
#include <wx/font.h>

#include "RenderEnums.hpp"

class wxImage;
class wxRect;

namespace Slic3r {
namespace GUI {
	class PixelBufferDescriptor;
    class GLTexture
    {
        class Compressor
        {
            struct Level
            {
                unsigned int w;
                unsigned int h;
                std::vector<unsigned char> src_data;
                std::vector<unsigned char> compressed_data;
                bool sent_to_gpu;

                Level(unsigned int w, unsigned int h, const std::vector<unsigned char>& data) : w(w), h(h), src_data(data), sent_to_gpu(false) {}
            };

            GLTexture& m_texture;
            std::vector<Level> m_levels;
            std::thread m_thread;
            // Does the caller want the background thread to stop?
            // This atomic also works as a memory barrier for synchronizing the cancel event with the worker thread.
            std::atomic<bool> m_abort_compressing;
            // How many levels were compressed since the start of the background processing thread?
            // This atomic also works as a memory barrier for synchronizing results of the worker thread with the calling thread.
            std::atomic<unsigned int> m_num_levels_compressed;

        public:
            explicit Compressor(GLTexture& texture) : m_texture(texture), m_abort_compressing(false), m_num_levels_compressed(0) {}
            ~Compressor() { reset(); }

            void reset();

            void add_level(unsigned int w, unsigned int h, const std::vector<unsigned char>& data);

            void start_compressing();

            bool unsent_compressed_data_available() const;
            void send_compressed_data_to_gpu();
            bool all_compressed_data_sent_to_gpu() const { return m_levels.empty(); }

        private:
            void compress();
        };

    public:
        enum ECompressionType : unsigned char
        {
            None,
            SingleThreaded,
            MultiThreaded
        };
		enum ESamplerWrapMode : uint8_t
        {
            Repeat,
            MirrorRepeat,
            Clamp,
            Border
        };

        struct UV
        {
            float u{ 0.0f };
            float v{ 0.0f };
        };

        struct Quad_UVs
        {
            UV left_bottom;
            UV right_bottom;
            UV right_top;
            UV left_top;
        };

        static Quad_UVs FullTextureUVs;

    protected:
        unsigned int m_id{INVAILD_ID};
        int m_width{ 0 };
        int m_height{ 0 };
        std::string m_source;
        Compressor m_compressor;
        ESamplerWrapMode   m_wrap_mode_u{ESamplerWrapMode::Clamp};
        ESamplerWrapMode   m_wrap_mode_v{ESamplerWrapMode::Clamp};
        ESamplerFilterMode m_mag_filter_mode{ESamplerFilterMode::Nearset};
        ESamplerFilterMode m_min_filter_mode{ESamplerFilterMode::Nearset};
        ESamplerType       m_sampler_type{ESamplerType::Sampler2D};
        ETextureFormat     m_internal_format{ETextureFormat::R8};
        EPixelFormat       m_pixel_format{EPixelFormat::R};
        EPixelDataType     m_pixel_data_type{EPixelDataType::UByte};

		// for buffer texture
        uint32_t m_buffer_id{UINT32_MAX};
        size_t m_buffer_size{0};
        // end for buffer texture

    public:
        GLTexture();
        virtual ~GLTexture();

        bool load_from_png_svg_file(const std::string& filename, bool use_mipmaps=true, bool compress=false
            , bool apply_anisotropy=false, unsigned int max_size_px=0);
        bool load_from_file_half(const std::string& filename,
                                                int                half_top,
                                                bool  use_mipmaps = true,
                                                ECompressionType   compression_type = ECompressionType::None,
                                                bool               apply_anisotropy = false);
        bool load_from_png_file(const std::string& filename, bool use_mipmaps, ECompressionType compression_type, bool apply_anisotropy,
                                wxRect* visible_bounds = nullptr);
        bool load_from_svg_file(const std::string& filename, bool use_mipmaps, bool compress
            , bool apply_anisotropy, unsigned int max_size_px = 0, unsigned int target_height_px = 0);

        //BBS load GLTexture from raw pixel data
        bool load_from_raw_data(const std::vector<unsigned char>& data, unsigned int w, unsigned int h,
                                bool apply_anisotropy = false, bool use_mipmaps = true);
        void copy_framebuffer_region(int x, int y, int width, int height);
        // meanings of states: (std::pair<int, bool>)
        // first field (int):
        // 0 -> no changes
        // 1 -> use white only color variant
        // 2 -> use gray only color variant
        // second field (bool):
        // false -> no changes
        // true -> add background color
        bool load_from_svg_files_as_sprites_array(const std::vector<std::string>& filenames, const std::vector<std::pair<int, bool>>& states, unsigned int sprite_size_px, bool compress);
        bool load_from_svg_files_as_sprites_array(const std::vector<std::string>&          filenames,
                                                  const std::vector<std::string>&          border_filenames,
                                                  const std::vector<std::pair<int, bool>>& states,
                                                  unsigned int                             sprite_size_px,
                                                  bool                                     compress,
                                                  const wxColour&                          neutral_tint = wxColour(),
                                                  const wxColour&                          disabled_tint = wxColour(),
                                                  float                                    svg_viewport = 0.0f);
        
        
        void reset(bool bReleaseByCaller = false);
        //BBS: add generate logic for text strings
        int m_original_width;
        int m_original_height;

        bool generate_texture_from_text(const std::string& text_str, wxFont& font, int& ww, int& hh, int &hl, wxColor background = *wxBLACK, wxColor foreground = *wxWHITE);
        bool generate_from_text(const std::string& text_str, wxFont& font, wxColor background = *wxBLACK,
                                wxColor foreground = *wxWHITE, bool use_mipmaps = false);
        bool generate_from_text_string(const std::string& text_str, wxFont& font, wxColor background = *wxBLACK, wxColor foreground = *wxWHITE);

        unsigned int get_id() const { return m_id; }
        int get_original_width() const { return m_original_width; }
        int get_width() const { return m_width; }
        int get_height() const { return m_height; }

        const std::string& get_source() const { return m_source; }

        bool unsent_compressed_data_available() const { return m_compressor.unsent_compressed_data_available(); }
        void send_compressed_data_to_gpu() { m_compressor.send_compressed_data_to_gpu(); }
        bool all_compressed_data_sent_to_gpu() const { return m_compressor.all_compressed_data_sent_to_gpu(); }
        void set_wrap_mode_u(ESamplerWrapMode mode);
        void set_wrap_mode_v(ESamplerWrapMode mode);
        void bind(uint8_t stage = 0);
        void unbind();

		GLTexture& set_width(uint32_t width);

        GLTexture& set_height(uint32_t height);

        GLTexture& set_sampler(ESamplerType sampler_type);

        GLTexture& set_internal_format(ETextureFormat format);

        GLTexture& set_pixel_data_type(EPixelDataType type);

        GLTexture& set_pixel_data_format(EPixelFormat format);

        GLTexture& set_mag_filter(ESamplerFilterMode filter);

        GLTexture& set_min_filter(ESamplerFilterMode filter);

        void read_back(std::vector<uint8_t>& pixel_data) const;

        void build();

        void set_image(size_t tLevel,
            uint32_t tXOffset, uint32_t tYOffset, uint32_t tZOffset,
            uint32_t tWidth, uint32_t tHeight, uint32_t tDepth,
            std::shared_ptr<PixelBufferDescriptor>& tpPixelBufferDesc) const;

        bool set_buffer(const std::vector<float>& t_buffer);
        bool set_buffer_range(size_t capacity_floats, size_t offset_floats, const std::vector<float>& data);

        bool valid() const noexcept { return m_id != INVAILD_ID; }
        bool vaild() { return m_id != INVAILD_ID; }

        static void render_texture(unsigned int tex_id, float left, float right, float bottom, float top);
        static void render_sub_texture(unsigned int tex_id, float left, float right, float bottom, float top, const Quad_UVs& uvs);

        static constexpr unsigned int INVAILD_ID = 0;
    private:
        bool load_from_png(
            const std::string& filename, bool use_mipmaps, ECompressionType compression_type, bool apply_anisotropy, wxImage* cache = nullptr,
            wxRect* visible_bounds = nullptr);
        bool load_from_svg(const std::string& filename, bool use_mipmaps, bool compress, bool apply_anisotropy, unsigned int max_size_px, unsigned int target_height_px = 0, bool bottom_half_only = false);

        friend class Compressor;
    };

} // namespace GUI
} // namespace Slic3r

#endif // slic3r_GLTexture_hpp_

