// The kernel calls behind occ_inspect.h.
#include "cad/occ_inspect.h"
#include "cad/occ_shim.hpp"

#include <BRepAdaptor_Surface.hxx>
#include <BRepGProp.hxx>
#include <BRepTools.hxx>
#include <GProp_GProps.hxx>
#include <GeomLib_IsPlanarSurface.hxx>
#include <Geom_Surface.hxx>
#include <gp_Ax3.hxx>

extern "C" bool occ_inspect_frame(Occ face, V *x, V *y) {
    return occ::guard("the frame of a round face", "", false, [&] {
        BRepAdaptor_Surface surface(TopoDS::Face(occ::shape_of(face)));
        gp_Ax3 frame;
        if (surface.GetType() == GeomAbs_Cylinder)
            frame = surface.Cylinder().Position();
        else if (surface.GetType() == GeomAbs_Cone)
            frame = surface.Cone().Position();
        else
            occ::refuse("the face is neither a cylinder nor a cone");
        *x = occ::from(frame.XDirection());
        *y = occ::from(frame.YDirection());
        return true;
    });
}

extern "C" bool occ_inspect_centre(Occ face, V *out) {
    return occ::guard("the middle of a face", "", false, [&] {
        const TopoDS_Face &f = TopoDS::Face(occ::shape_of(face));
        Handle(Geom_Surface) surface = BRep_Tool::Surface(f);
        if (GeomLib_IsPlanarSurface(surface, 1e-6).IsPlanar()) {
            GProp_GProps props;
            BRepGProp::SurfaceProperties(f, props);
            *out = occ::from(props.CentreOfMass());
        } else {
            double u0, u1, v0, v1;
            BRepTools::UVBounds(f, u0, u1, v0, v1);
            *out = occ::from(surface->Value(0.5 * (u0 + u1), 0.5 * (v0 + v1)));
        }
        return true;
    });
}
