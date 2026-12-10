%{load:%{_ow_macros}}
%global debug_package %{nil}
%global __os_install_post %{nil}
%global _build_id_links none
Name:           openwave-appd
Version:        %{_ow_version}
Release:        %{_ow_release}
Summary:        OpenWave application catalog, launcher and lifecycle service
License:        MIT
AutoReqProv:    no
Requires:       openwave-platform
Requires:       openwave-filesystem
Requires:       openwave-runtime
Requires:       openwave-appdeploy

%description
appd (org.openwave.Applications) owns the application catalog, launching,
sandbox setup and Android integration. The executables are immutable and
package-managed. openwave-launch is the stable client entrypoint referenced by
application desktop entries.

%install
cp -a %{_ow_stage}/. %{buildroot}/

%files
%dir %attr(0755,root,root) %{_ow_servicedir com.openwave.appd}
%dir %attr(0755,root,root) %{_ow_servicedir com.openwave.appd}/bin
%attr(0755,root,root) %{_ow_servicedir com.openwave.appd}/bin/appd
%attr(0755,root,root) %{_ow_servicedir com.openwave.appd}/bin/openwave-namespace-keeper
%attr(0755,root,root) %{_ow_servicesdir}/openwave-launch
%config(noreplace) %attr(0644,root,root) /etc/openwave/appd.conf
%attr(0644,root,root) /usr/share/dbus-1/system.d/org.openwave.Applications.conf
%attr(0644,root,root) %{_ow_unitdir}/com.openwave.appd.service
%attr(0644,root,root) %{_ow_presetdir}/50-com.openwave.appd.preset
%attr(0644,root,root) %{_ow_tmpfilesdir}/com.openwave.appd.conf

%post
%ow_service_post com.openwave.appd.service

%preun
%ow_service_preun com.openwave.appd.service

%postun
%ow_service_postun
