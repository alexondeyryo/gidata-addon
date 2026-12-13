// GiData.cpp — аддон ReShade (собирается в x86, на выходе GiData.addon32)
#include <reshade.hpp>
#include <reshade_api.hpp>
#include <reshade_api_device.hpp>
#include <reshade_api_resource.hpp>
#include <reshade_api_effect_runtime.hpp>
#include <reshade_events.hpp>

#include <cstring>

using namespace reshade;
using namespace reshade::api;

namespace
{
    struct GiRing
    {
        resource       color[2] = {}, depth[2] = {};
        resource_view  srv_color[2] = {}, srv_depth[2] = {};
        uint32_t       width = 0, height = 0;
        format         color_fmt = format::unknown, depth_fmt = format::unknown;
        uint32_t       frame = 0;
        bool           ready = false;
    };

    GiRing                  g_ring;
    effect_uniform_variable g_u_ready = {};

    void destroy_ring(device *dev)
    {
        for (uint32_t i = 0; i < 2; ++i)
        {
            if (g_ring.srv_color[i] != 0) { dev->destroy_resource_view(g_ring.srv_color[i]); g_ring.srv_color[i] = {}; }
            if (g_ring.srv_depth[i] != 0) { dev->destroy_resource_view(g_ring.srv_depth[i]); g_ring.srv_depth[i] = {}; }
            if (g_ring.color[i] != 0)     { dev->destroy_resource(g_ring.color[i]);          g_ring.color[i] = {}; }
            if (g_ring.depth[i] != 0)     { dev->destroy_resource(g_ring.depth[i]);          g_ring.depth[i] = {}; }
        }
        g_ring.width = g_ring.height = 0;
        g_ring.ready = false;
    }

    bool create_ring(device *dev, const resource_desc &cdesc, const resource_desc &ddesc)
    {
        destroy_ring(dev);
        g_ring.width     = cdesc.texture.width;
        g_ring.height    = cdesc.texture.height;
        g_ring.color_fmt = cdesc.texture.format;
        g_ring.depth_fmt = ddesc.texture.format;

        for (uint32_t i = 0; i < 2; ++i)
        {
            resource_desc cd = cdesc;
            cd.type = resource_type::texture_2d;
            cd.texture.levels  = 1;
            cd.texture.samples = 1; // MSAA-цель копией не берётся, см. примечания
            cd.usage = resource_usage::copy_dest | resource_usage::shader_resource;
            if (!dev->create_resource(cd, nullptr, resource_usage::copy_dest, &g_ring.color[i]))
                return false;
            if (!dev->create_resource_view(g_ring.color[i], resource_usage::shader_resource,
                    resource_view_desc(cdesc.texture.format, 0, 1, 0, 1), &g_ring.srv_color[i]))
                return false;

            resource_desc dd = ddesc;
            dd.type = resource_type::texture_2d;
            dd.texture.levels  = 1;
            dd.texture.samples = 1;
            dd.usage = resource_usage::copy_dest | resource_usage::shader_resource;
            if (!dev->create_resource(dd, nullptr, resource_usage::copy_dest, &g_ring.depth[i]))
                return false;
            // приводим формат глубины к обычному текстурному (как это делает сам ReShade)
            if (!dev->create_resource_view(g_ring.depth[i], resource_usage::shader_resource,
                    resource_view_desc(format_to_default_typed(ddesc.texture.format, 0), 0, 1, 0, 1), &g_ring.srv_depth[i]))
                return false;
        }
        return true;
    }

    void update_uniforms(effect_runtime *runtime)
    {
        if (g_u_ready == 0)
        {
            // ищем юниформ по аннотации source = "fill_gi_ready",
            // чтобы не зависеть от имени файла эффекта
            runtime->enumerate_uniform_variables(nullptr,
                [](effect_runtime *rt, effect_uniform_variable var, void *)
                {
                    char source[64] = {};
                    if (rt->get_annotation_string_from_uniform_variable(var, "source", source) &&
                        std::strcmp(source, "fill_gi_ready") == 0)
                        g_u_ready = var;
                });
        }
        if (g_u_ready != 0)
            runtime->set_uniform_value_int(g_u_ready, g_ring.ready ? 1 : 0);
    }

    void on_begin_render_effects(effect_runtime *runtime, command_list *cmd_list,
                                 resource_view rtv, resource_view rtv_srgb)
    {
        device *dev    = runtime->get_device();
        resource color = runtime->get_current_back_buffer();
        resource depth = runtime->get_current_depth_stencil();
        if (color == 0 || depth == 0) { update_uniforms(runtime); return; }

        resource_desc cdesc = dev->get_resource_desc(color);
        resource_desc ddesc = dev->get_resource_desc(depth);

        if (cdesc.texture.width != g_ring.width || cdesc.texture.height != g_ring.height ||
            cdesc.texture.format != g_ring.color_fmt || ddesc.texture.format != g_ring.depth_fmt)
        {
            if (!create_ring(dev, cdesc, ddesc))
                destroy_ring(dev);
        }
        if (!g_ring.ready) { update_uniforms(runtime); return; }

        const uint32_t cur  = g_ring.frame % 2;
        const uint32_t prev = (g_ring.frame + 1) % 2;

        // копируем текущий кадр в свой слот кольцевого буфера
        cmd_list->barrier(color, resource_usage::render_target,  resource_usage::copy_source);
        cmd_list->barrier(depth, resource_usage::depth_stencil,  resource_usage::copy_source);
        cmd_list->barrier(g_ring.color[cur], resource_usage::shader_resource, resource_usage::copy_dest);
        cmd_list->barrier(g_ring.depth[cur], resource_usage::shader_resource, resource_usage::copy_dest);

        cmd_list->copy_resource(color, g_ring.color[cur]);
        cmd_list->copy_resource(depth, g_ring.depth[cur]);

        cmd_list->barrier(g_ring.color[cur], resource_usage::copy_dest, resource_usage::shader_resource);
        cmd_list->barrier(g_ring.depth[cur], resource_usage::copy_dest, resource_usage::shader_resource);
        cmd_list->barrier(depth, resource_usage::copy_source, resource_usage::depth_stencil);
        cmd_list->barrier(color, resource_usage::copy_source, resource_usage::render_target);

        // прошлый кадр отдаём эффекту через семантики
        runtime->update_texture_bindings("GICOLOR_PREV", g_ring.srv_color[prev], g_ring.srv_color[prev]);
        runtime->update_texture_bindings("GIDEPTH_PREV", g_ring.srv_depth[prev], g_ring.srv_depth[prev]);

        update_uniforms(runtime);
        g_ring.frame++;
    }

    void on_destroy_device(device *dev) { destroy_ring(dev); }
}

INIT
{
    reshade::register_addon(instance);
    reshade::register_event<reshade::addon_event::reshade_begin_render_effects>(on_begin_render_effects);
    reshade::register_event<reshade::addon_event::destroy_device>(on_destroy_device);
}
EXIT
{
    reshade::unregister_event<reshade::addon_event::destroy_device>(on_destroy_device);
    reshade::unregister_event<reshade::addon_event::reshade_begin_render_effects>(on_begin_render_effects);
    reshade::unregister_addon(instance);
}
