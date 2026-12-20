%{load:%{_ow_macros}}
%global debug_package %{nil}
%global __os_install_post %{nil}
%global _build_id_links none
Name:           openwave-permissiond
Version:        %{_ow_version}
Release:        %{_ow_release}
Summary:        OpenWave permission broker
License:        MIT
AutoReqProv:    no
Requires:       openwave-platform
Requires:       openwave-filesystem
Requires:       openwave-runtime
Requires:       openwave-appd

%description
permissiond is the system-bus authority for brokered application permissions
(org.openwave.Permissions). The executable is immutable and package-managed;
its policy store is persistent data below /Data/System/Services.

%install
cp -a %{_ow_stage}/. %{buildroot}/

%files
%dir %attr(0755,root,root) %{_ow_servicedir com.openwave.permissiond}
%dir %attr(0755,root,root) %{_ow_servicedir com.openwave.permissiond}/bin
%attr(0755,root,root) %{_ow_servicedir com.openwave.permissiond}/bin/permissiond
%attr(0644,root,root) %{_ow_unitdir}/com.openwave.permissiond.service
%attr(0644,root,root) %{_ow_presetdir}/50-com.openwave.permissiond.preset
%attr(0644,root,root) %{_ow_tmpfilesdir}/com.openwave.permissiond.conf
%attr(0644,root,root) /usr/share/dbus-1/system.d/org.openwave.Permissions.conf
%attr(0644,root,root) /etc/openwave/permissions.d/overlay.display.json

%post
%ow_service_post com.openwave.permissiond.service

%preun
%ow_service_preun com.openwave.permissiond.service

%postun
%ow_service_postun
